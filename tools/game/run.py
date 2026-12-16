"""Launch a fresh game test from the private portable MO2 instance only."""
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import re
import secrets
import shutil
import subprocess
import time

import psutil
import win32api
import win32event
import win32process

SYNCHRONIZE = 0x00100000
PROCESS_QUERY_LIMITED_INFORMATION = 0x1000

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / "out"
BUILD = OUT / "lab"
NAMES = ("DynamicStringDistributor", "DSDGameProbe")
LOGS = [n + ".log" for n in (*NAMES, "f4se", "f4se_loader", "f4se_steam_loader", "XDI")]
# Diagnostic CMake options for this run only (--diagnostic NAME), e.g. DSD_TRACE_PERSISTENT
DEFINES = {}
# Written by the probe's fault recorder after qqq (crash experiments)
FAULTS = ["DSDGameProbe.fault.txt", "DSDGameProbe.dmp"]


def require(ok, reason):
    if not ok:
        raise RuntimeError(reason)


def digest(file):
    with file.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def check_idle():
    running = {p.info["name"].lower() for p in psutil.process_iter(["name"]) if p.info["name"]}
    require("steam.exe" in running, "Start Steam before running the lab")
    require(not running.intersection({"modorganizer.exe", "fallout4.exe", "f4se_loader.exe"}),
            "Another game or MO2 session is active. Refusing to forward this run.")


def build(run):
    deps = ROOT / "build/vcpkg_installed"
    require((deps / "x64-windows-static-md/include").is_dir(), "Missing local dependencies")
    with (run / "compile.log").open("xb") as log:
        def invoke(args):
            subprocess.run(["cmake", *args], cwd=ROOT, stdin=subprocess.DEVNULL, stdout=log,
                           stderr=subprocess.STDOUT, check=True, timeout=900)
        # Diagnostic options are reset on every build, so a cached ON never leaks into a later run.
        diagnostics = {"DSD_TRACE_LOOKS": "OFF", "DSD_TRACE_PERSISTENT": "OFF", **DEFINES}
        invoke(["--preset", "vs2022", "-B", BUILD, "-DDSD_BUILD_GAME_PROBE=ON",
                *(f"-D{k}={v}" for k, v in diagnostics.items()), "-DVCPKG_MANIFEST_INSTALL=OFF",
                f"-DVCPKG_INSTALLED_DIR={deps.as_posix()}",
                f"-DCMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE={run.as_posix()}"])
        invoke(["--build", BUILD, "--config", "Release", "--parallel", "3", "--target", *NAMES])


def snapshot(source, docs):
    targets = [source / "ModOrganizer.ini"]
    for directory in (source / "profiles", docs / "Saves", docs / "__MO_Saves"):
        targets.extend(p for p in directory.rglob("*") if p.is_file())
    targets.extend(docs.glob("*.ini"))
    for name in ("F4 Dynamic String Distributor (dev)", "DSD 1.1.0 test"):
        targets.extend(p for p in (source / "mods" / name).rglob("*") if p.is_file())
    return {str(p): digest(p) for p in targets}


def check_lab(cfg):
    lab = Path(cfg["lab"]).resolve()
    source = Path(cfg["source"]).resolve()
    require(source != lab and source not in lab.parents and lab not in source.parents, "Not isolated")
    require(json.loads((lab / "DSD-LAB.json").read_text(encoding="utf8")) == cfg, "Wrong lab")
    require((lab / "portable.txt").is_file(), "Not portable")
    profile = lab / "profiles/DSD Lab"
    ini = (lab / "ModOrganizer.ini").read_text(encoding="utf-8-sig")
    require("selected_profile=@ByteArray(DSD Lab)" in ini.splitlines(), "Wrong active profile")
    require(not re.search(r"(?im)^\s*(?:base|profiles?|mod|mods|overwrite)_directory\s*=", ini),
            "Custom MO2 paths are not allowed")
    game = Path(cfg["game"]).resolve()
    require({"1\\binary=" + game.as_posix() + "/f4se_loader.exe", "1\\title=F4SE", "1\\arguments=",
             "1\\workingDirectory=" + game.as_posix(),
             "gamePath=@ByteArray(" + str(game).replace("\\", "\\\\") + ")"}.issubset(ini.splitlines()),
            "Unexpected game or F4SE configuration")
    require(not list((game / "Data/F4SE/Plugins").glob("*.dll")), "Extra F4SE plugins in stock game")
    for folder in [profile, profile / "saves", lab / "mods", lab / "overwrite", lab / "runs"]:
        require(folder.is_dir() and folder.resolve() == folder, f"Not private: {folder}")
    settings = (profile / "settings.ini").read_text(encoding="utf-8-sig")
    require({"LocalSaves=true", "LocalSettings=true"}.issubset(settings.splitlines()), "Local saves/INI required")
    for filename in ("modlist.txt", "plugins.txt"):
        path = profile / filename
        require(path.resolve() == path and path.stat().st_nlink == 1, f"Shared {filename}")
    require("sLocalSavePath=__MO_Saves\\" in (profile / "fallout4custom.ini").read_text(encoding="utf-8-sig"),
            "Missing MO2 local save redirect")
    require(not list((lab / "overwrite").rglob("*.dll")), "Unexpected DLL in overwrite")
    return lab, profile


def stage(lab, profile, run, token, started, mode, source, binaries=None, names=NAMES):
    label = "DSD Run " + token
    plugins = lab / "mods" / label / "F4SE/Plugins"
    plugins.mkdir(parents=True)
    hashes = {}
    for stem in names:
        binary = (binaries or run) / (stem + ".dll")
        require(binary.stat().st_mtime_ns >= started and binary.stat().st_size > 0, "Stale build")
        target = plugins / binary.name
        shutil.copyfile(binary, target)
        hashes[stem] = digest(binary)
        require(target.stat().st_mtime_ns >= started and digest(target) == hashes[stem], "Staging mismatch")
    survey = not mode and "DSD_TRACE_PERSISTENT" in DEFINES
    (plugins / "DSDGameProbe.run").write_text(token + "\n" + ("survey" if survey else mode), encoding="ascii")
    if "DynamicStringDistributor" not in names:
        # Control arm: the probe alone, no DSD settings or translations
        (profile / "plugins.txt").write_text("", encoding="utf8")
        write_modlist(lab, profile, label)
        return hashes
    (plugins / "DynamicStringDistributor.ini").write_text(
        "[General]\nbEnablePlayerRef=false\nfUpdateInterval=1.0\nbRefreshInstanceNames=false\n"
        # wheel-release keeps the shipped default (debug log off), so no trace line exists to check
        + ("[Debug]\nbEnableDebugLog=true\n" if mode and mode != "wheel-release" else ""), encoding="ascii")
    folder = plugins / "DynamicStringDistributor/overwrite"
    folder.mkdir(parents=True)
    rows = [{"form_id": "0000000F|Fallout4.esm", "type": "MISC FULL", "index": 1, "string": "DSD-" + token},
            {"form_id": "00000007|Fallout4.esm", "type": "NPC_ FULL", "index": 1, "string": "Blocked-" + token},
            {"form_id": "000179FF|Fallout4.esm", "type": "NPC_ FULL", "index": 1, "string": "Inside-" + token,
             "conditions": ["PlayerRef IsInInterior NONE NONE == 1"]}]
    if not mode:
        # Only the persistent cache can reach this activator's references (see Probe.cpp, Step::outside)
        rows.append({"form_id": "0023AD18|Fallout4.esm", "type": "ACTI FULL", "index": 1, "string": "Outside-" + token,
                     "conditions": ["PlayerRef IsInInterior NONE NONE == 0"]})
        # A target created after the cache was filled (Probe.cpp, Step::outside)
        rows.append({"form_id": "001DE6F6|Fallout4.esm", "type": "ACTI FULL", "index": 1, "string": "Placed-" + token,
                     "conditions": ["PlayerRef IsInInterior NONE NONE == 0"]})
        # Two references of one base with different answers (Probe.cpp, Step::shared)
        rows.append({"form_id": "001DE6FB|Fallout4.esm", "type": "ACTI FULL", "index": 1, "string": "Shared-" + token,
                     "conditions": ["Self GetDistance PlayerRef NONE < 600"]})
        # A short name written and restored (Probe.cpp: SHORT lines compare the stored bytes)
        rows.append({"form_id": "0015384F|Fallout4.esm", "type": "NPC_ SHRT", "index": 1, "string": "Short-" + token,
                     "conditions": ["PlayerRef IsInInterior NONE NONE == 1"]})
    if mode:
        for ident in (0x237B6, 0x237BC, 0x237B4, 0x13862E, 0x13862F, 0x237BA, 0x13862B, 0x13862C, 0x13862D):
            for kind, prefix in (("INFO RNAM", "P"), ("INFO NAM1", "R")):
                inside = int(ident == 0x237BC or (ident == 0x237B6 and prefix == "P"))
                rows.append({"form_id": f"{ident:08X}|Fallout4.esm", "type": kind, "index": 1,
                             "string": f"{prefix}{ident:X}-{token}",
                             "conditions": [f"PlayerRef IsInInterior NONE NONE == {inside}"]})
        rows.append({"form_id": "000237A8|Fallout4.esm", "type": "DIAL FULL", "index": 1,
                     "string": "Topic-" + token, "conditions": ["PlayerRef IsInInterior NONE NONE == 0"]})
    if mode == "xdi":
        xdi = source / "mods/Extended Dialogue Interface"
        for name in ("XDI.esm", "XDI - Main.ba2", "F4SE/Plugins/XDI.dll"):
            target = lab / "mods" / label / name
            shutil.copyfile(xdi / name, target)
            require(digest(target) == digest(xdi / name), "XDI copy mismatch")
            hashes[name] = digest(target)
    (profile / "plugins.txt").write_text("*XDI.esm\n" if mode == "xdi" else "", encoding="utf8")
    (folder / "lab.json").write_text(json.dumps(rows), encoding="utf8")
    write_modlist(lab, profile, label)
    return hashes


def write_modlist(lab, profile, label):
    inactive = sorted("-" + p.name for p in (lab / "mods").iterdir()
                      if p.is_dir() and p.name not in (label, "DSD Address Library"))
    (profile / "modlist.txt").write_text("\n".join(["+" + label, "+DSD Address Library", *inactive]) + "\n",
                                         encoding="utf8")


def start_mo(lab, start):
    # Ask the Windows desktop to launch the portable GUI. MO2 must manage
    # its own process job for the virtual filesystem and F4SE.
    from win32com.client import Dispatch
    from win32com.shell import shellcon
    windows = Dispatch("Shell.Application").Windows()
    desktop = windows.FindWindowSW(0, 0, shellcon.SWC_DESKTOP, 0, shellcon.SWFO_NEEDDISPATCH)
    exe = lab / "ModOrganizer.exe"
    desktop.Document.Application.ShellExecute(str(exe), '-p "DSD Lab" run -e F4SE', str(lab), "open", 1)
    deadline = time.monotonic() + 20
    while time.monotonic() < deadline:
        for p in psutil.process_iter(["name", "exe", "create_time"]):
            if (p.info["name"] == exe.name and p.info["exe"] and Path(p.info["exe"]) == exe
                    and p.info["create_time"] >= start / 1e9 and "DSD Lab" in p.cmdline()):
                print("MO2 PID", p.pid, flush=True)
                # Hold a handle so the exit code stays readable even if MO2 exits before the game does
                handle = win32api.OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, False, p.pid)
                return p, handle
        time.sleep(0.25)
    raise TimeoutError("No fresh lab MO2 process")


def watch_desktop(game, start, token, logdir, mo):
    print("Waiting for lab MO2 to start F4SE", flush=True)
    deadline = time.monotonic() + (90 if mo else 240)
    probe = logdir / "DSDGameProbe.log"
    while time.monotonic() < deadline:
        if probe.is_file() and probe.stat().st_mtime_ns >= start:
            text = probe.read_text(encoding="utf8", errors="replace")
            match = re.search(rf"ARMED {token} pid=(\d+)", text)
            if match:
                process = psutil.Process(int(match[1]))
                require(Path(process.exe()) == game / "Fallout4.exe" and process.create_time() >= start / 1e9,
                        "Unexpected game process")
                try:
                    return process.wait(timeout=240)
                except psutil.TimeoutExpired:
                    process.terminate()
                    process.wait(timeout=15)
                    raise
        require(not mo or mo.is_running(), "MO2 exited before the test plugin started")
        time.sleep(1)
    raise TimeoutError("No fresh game test log")


def launch(lab, docs, run, token, game, desktop, strict=True):
    """Returns (start, Fallout4 exit status, MO2 exit status). strict: a nonzero exit raises."""
    logdir = docs / "F4SE"
    previous = run / "previous"
    previous.mkdir()
    for name in LOGS:
        if (logdir / name).is_file():
            shutil.copy2(logdir / name, previous / name)
    check_idle()
    start = time.time_ns()
    permit = win32event.CreateEvent(None, False, True, "Local\\DSDGameTest-" + token)
    mo_status = None
    try:
        mo, mo_handle = (None, None) if desktop else start_mo(lab, start)
        try:
            status = watch_desktop(game, start, token, logdir, mo)
        finally:
            if mo:
                try:
                    if win32event.WaitForSingleObject(mo_handle, 20000) != win32event.WAIT_OBJECT_0:
                        mo.terminate()
                        mo.wait(timeout=10)
                        raise TimeoutError("MO2 did not exit within 20 s")
                    mo_status = win32process.GetExitCodeProcess(mo_handle)
                finally:
                    mo_handle.Close()
                if strict:
                    require(mo_status == 0, f"MO2 exit {mo_status}")
    finally:
        permit.Close()
        for name in LOGS + FAULTS:
            file = logdir / name
            if file.exists() and file.stat().st_mtime_ns >= start:
                shutil.copy2(file, run / name)
    if strict:
        require(status == 0, f"Fallout4 exit {status}")
    return start, status, mo_status


def evaluate(run, token, profile, hashes, start):
    probe = (run / "DSDGameProbe.log").read_text(encoding="utf8", errors="replace")
    dsd = (run / "DynamicStringDistributor.log").read_text(encoding="utf8", errors="replace")
    require(f"READY {token} pid=" in probe and f"RESULT {token} PASS" in probe and "COMMAND qqq" in probe,
            "Probe did not finish")
    require("POSTSAVE 1" in probe and "POSTLOAD 2" in probe, "Missing game save or reload")
    require("Conditions: 5 entries with conditions, 5 compiled, 0 ignored" in dsd,
            "Unexpected condition compilation")
    require(re.search(r"NPC_ FULL\s*:\s*2 stored,\s*0 shadowed", dsd) and
            re.search(r"NPC_ FULL\s*:\s*0 applied .*0 form missing,\s*0 wrong type,\s*0 deferred,\s*2 skipped", dsd),
            "Missing player exclusion or conditional NPC")
    cache = cache_hit_rate(dsd, probe)
    cache["paused_loads"] = load_pauses(dsd, probe)
    if "DSD_TRACE_PERSISTENT" in DEFINES:
        sites = dict(re.findall(r"SITE (\w+) ([0-9A-F]{8})", probe))
        require(set(sites) == {"Sanctuary", "Drumlin", "DiamondCity"} and len(set(sites.values())) == 3,
                f"Expected three distinct outdoor cells: {sites}")
        samples = re.findall(r"\[Survey\] cell=(\w+) outside=(\d+) targets=(\d+) actors=(\d+) missed=(\d+) "
                             r"cached=(\d+) walked=(\d+) scan_us=(\d+)", dsd)
        require(samples and all(int(row[4]) == 0 for row in samples), "Full scan found missed targets")
        cache["survey"] = {}
        for name, cell in sites.items():
            rows = [list(map(int, row[1:])) for row in samples if row[0] == cell]
            # walked == 0: the tick kept the cache and checked only its candidates
            kept = [r for r in rows if r[5] == 0]
            require(len(rows) >= 4 and kept, f"No sustained cache use at {name}")
            cache["survey"][name] = {"cell": cell, "ticks": len(rows), "kept_ticks": len(kept),
                                     "max_outside": max(r[0] for r in rows), "max_targets": max(r[1] for r in rows),
                                     "max_actors": max(r[2] for r in rows), "missed": 0,
                                     "max_cached": max(r[4] for r in rows),
                                     "max_scan_us": max(r[6] for r in rows),
                                     "max_kept_scan_us": max(r[6] for r in kept)}
    # Reach: the activator that no loaded cell lists was renamed soon after arrival (Probe.cpp, Step::outside).
    # Its references entered the cache at the load refresh, so this does not test how soon a new target is found.
    renamed = re.search(r"ACTIVATOR renamed (\d+) ms after arrival", probe)
    require(renamed and int(renamed[1]) <= 3000, "Cached activator not renamed within 3 s outdoors")
    cache["activator_renamed_ms"] = int(renamed[1])
    # A target reference created after the cache was filled is found within a few ticks, not at the 60 s refresh.
    placed = re.search(r"PLACED renamed (\d+) ms after placement", probe)
    require(placed and int(placed[1]) <= 2500, "Placed activator not renamed within 2.5 s")
    cache["placed_renamed_ms"] = int(placed[1])
    # A shared base name follows "any loaded reference allows it", whichever reference the scan reaches last
    # The read-back distances must match each phase: near is well inside 600 units, far well outside.
    shared = {}
    near = {"near=second": (False, True), "near=first": (True, False), "near=none": (False, False),
            "near=again": (True, False)}
    for phase, label, ok, samples, d0, d1 in re.findall(
            r"SHARED phase=(\d) (near=\w+) ok=(\d+) of (\d+) dist=(-?\d+),(-?\d+)", probe):
        require(int(samples) >= 6 and ok == samples, f"Shared base {label}: {ok} of {samples} samples as expected")
        for distance, is_near in zip((int(d0), int(d1)), near[label]):
            require(0 <= distance < 400 if is_near else distance > 1000, f"Shared base {label}: distances {d0}, {d1}")
        shared[label] = {"samples": int(samples), "distances": [int(d0), int(d1)]}
    require(set(shared) == set(near), f"Missing shared base phases: {sorted(shared)}")
    require(re.search(r"SHARED unloaded name=.* original", probe), "Shared base name not restored once unloaded")
    cache["shared_base"] = shared
    # The short name is written behind its own localization prefix and restored byte for byte
    raw = dict(re.findall(r"SHORT (base|translated|restored) raw=([0-9A-F]*)", probe))
    require(set(raw) == {"base", "translated", "restored"} and raw["base"] and raw["restored"] == raw["base"],
            f"Short name not restored exactly: {raw}")
    base = bytes.fromhex(raw["base"])
    cache["short_name"] = {"localized_prefix": base.startswith(b"<ID="), "base": base.decode("utf8", "replace"),
                           "translated": bytes.fromhex(raw["translated"]).decode("utf8", "replace")}
    saves = [p for p in (profile / "saves").glob("*.fos") if p.name.lower() == f"dsd{token}.fos"
             and p.stat().st_size > 0 and p.stat().st_mtime_ns >= start]
    require(len(saves) == 1, f"Expected one new local save, found {len(saves)}")
    return {"run": token, "started_ns": start, "dll_sha256": hashes, "save": saves[0].name,
            "save_sha256": digest(saves[0]), "logs": {p.name: digest(p) for p in run.glob("*.log")},
            "persistent_cache": cache,
            "scope": "game fields, player exclusion, indoor/outdoor, two loads, condition scan, "
                     "persistent cache hit rate and reach, shared base names, unloaded base restore, "
                     "NPC short name restore, clean exit"}


TOTALS = re.compile(r"totals: kept (\d+) of (\d+), refreshed load (\d+) table (\d+) 60 s (\d+), "
                    r"persistent-only matches (\d+)")


def load_pauses(dsd, probe):
    """Every save load drops the cached references first, and no tick runs until the load ends."""
    loads = len(re.findall(r"POSTLOAD \d+", probe))
    lines = dsd.splitlines()
    starts = [i for i, line in enumerate(lines) if "ConditionScan: save load starting; scan paused" in line]
    require(len(starts) == loads, f"{len(starts)} scan pauses for {loads} save loads")
    for i in starts:
        # The pause logs the totals it drops; the next drop is OnGameLoaded's, after the load.
        drops = [int(m[2]) for line in lines[i + 1:] if "ConditionScan: cache totals:" in line
                 for m in [TOTALS.search(line)] if m][:2]
        require(len(drops) == 2 and drops[0] == drops[1], f"A tick ran during a save load ({drops})")
    return loads


def cache_hit_rate(dsd, probe):
    """Persistent cache hit rate over steady ticks, from the DLL's cumulative totals (the last line covers the most)."""
    totals = [tuple(map(int, m.groups())) for m in TOTALS.finditer(dsd)]
    require(totals, "No persistent cache totals in the DSD log")
    kept, ticks, load, table, timer, persistent_only = max(totals, key=lambda t: t[1])
    require(kept + load + table + timer == ticks, "Cache totals do not add up")
    # Load and table refreshes are forced: the cache starts empty. Everything else is a steady tick.
    steady = ticks - load - table
    loads = len(re.findall(r"POSTLOAD \d+", probe))
    require(steady >= 20, f"Too few steady ticks to measure ({steady})")
    require(load <= loads + 1, f"{load} load refreshes for {loads} game loads")
    rate = kept / steady
    # A refresh in a steady tick can only be the 60 s timer.
    require(rate >= 0.9, f"Cache hit rate {rate:.0%} over {steady} steady ticks")
    require(persistent_only > 0, "The cache never supplied a reference that no loaded cell lists")
    print(f"Persistent cache: kept {kept} of {steady} steady ticks ({rate:.0%}), {timer} timer refreshes, "
          f"{persistent_only} persistent-only matches", flush=True)
    return {"ticks": ticks, "steady_ticks": steady, "kept": kept, "hit_rate": round(rate, 4),
            "refreshed": {"load": load, "table": table, "60 s": timer},
            "persistent_only_matches": persistent_only}


def menu_frame(probe, token, mode):
    """Require all four labels at once, in their own visible display objects."""
    positive = ("237BA", "13862B", "13862C", "13862D")
    negative = ("237B4", "13862E", "13862F")
    frames = []
    for line in probe.splitlines():
        if f"MENU {token} nodes=" not in line:
            continue
        # A walk that hit a node, depth or child limit may have missed a label, so it proves nothing
        require(re.search(r"nodes=\d+ truncated=0(?: \||$)", line), f"Truncated or unmarked {mode} menu walk: {line[:200]}")
        fields = {}
        for part in line.split(" | ")[1:]:
            path, _, value = part.partition("=")
            if mode == "xdi":
                if ":List_mc/" in path and path.endswith(":textField"):
                    fields[path] = value
            elif path.endswith(":textField_tf"):
                match = re.fullmatch(r"Menu_mc/0:FadeHolder_mc/\d+:(\w+)/0:Holder/0:Button_mc/0:textField_tf", path)
                if match:
                    require(match[1] not in fields, f"Duplicate wheel choice: {match[1]}")
                    fields[match[1]] = value
        if not fields:
            continue
        require(len(fields) == 4, f"Incomplete or extra {mode} choices: {fields}")
        if mode == "xdi":
            labels = list(fields.values())
            require(labels[0] == f"R237B6-{token}"
                    and labels[1] in {f"R{i}-{token}" for i in positive}
                    and labels[2] in {f"R{i}-{token}" for i in negative}
                    and labels[3] == "Tell me a joke.", f"Unexpected visible XDI list: {fields}")
            frames.append(fields)
            continue
        require(fields.get("Neutral") == "SARCASTIC" and fields.get("Question") == f"Topic-{token}".upper()
                and fields.get("Positive") in {f"P{i}-{token}".upper() for i in positive}
                and fields.get("Negative") in {f"P{i}-{token}".upper() for i in negative},
                f"Unexpected visible wheel: {fields}")
        frames.append(fields)
    require(len(frames) >= 2, f"Missing repeated four-choice {mode} menu readback")
    return {"frames": len(frames), "last": frames[-1]}


def dialogue_result(run, token, hashes, start, mode):
    probe = (run / "DSDGameProbe.log").read_text(encoding="utf8", errors="replace")
    dsd = (run / "DynamicStringDistributor.log").read_text(encoding="utf8", errors="replace")
    require(f"RESULT {token} SCENE" in probe and "COMMAND qqq" in probe
            and "SCENE 00017C71 phase=1" in probe and "interior=false" in probe, "No Takahashi choices")
    require("Conditions: 20 entries with conditions, 20 compiled, 0 ignored" in dsd, "Conditions missing")
    # The checks below read the debug trace, capped per data load. A capped trace fails here, not as a missing line.
    require("Dialogue options: trace limit" not in dsd, "Dialogue trace reached its line limit")
    menu = menu_frame(probe, token, mode)
    if mode == "wheel-release":
        # Keep the one-time diagnostics as an independent check with the debug trace disabled.
        require("XDI.dll is not loaded" in dsd and "Wheel option" not in dsd, "Debug trace present or XDI loaded")
        hit = re.search(r"Dialogue options: first wheel option replaced \(button \d, (INFO RNAM|DIAL FULL), "
                        r"INFO ([0-9A-F]{8})\)", dsd)
        allowed = {f"{i:08X}" for i in (0x237B4, 0x13862E, 0x13862F, 0x237BA, 0x13862B, 0x13862C, 0x13862D)}
        require(hit and (hit[2] in allowed and hit[1] == "INFO RNAM" or hit[2] == "000237B6" and hit[1] == "DIAL FULL"),
                f"Unexpected first wheel replacement: {hit[0] if hit else None}")
        require("Dialogue options: first wheel option left as is (button" in dsd, "No wheel option left as is")
        return {"run": token, "started_ns": start, "scope": mode, "menu": menu,
                "first_hit": hit[0], "sha256": hashes,
                "logs": {p.name: digest(p) for p in run.glob("*.log")}}
    if mode == "wheel":
        require("XDI.dll is not loaded" in dsd
                and f"INFO 000237B6 topic 000237A8 -> DIAL FULL 000237A8 text=Topic-{token}" in dsd
                and re.search(r"miss, INFO 000237BC topic 000237A9 text=Sarcastic$", dsd, re.M),
                "Wheel fallback missing or original English prompt changed")
    else:
        original = re.search(r"XDI original 000237B6 prompt=(.+?) response=", dsd)
        require("XDI GetDialogueOptions wrapped" in dsd and original
                and f"XDI fields 000237B6 prompt={original[1]} response=R237B6-{token}" in dsd
                and "XDI original 000237BC prompt=Sarcastic response=Tell me a joke." in dsd
                and re.search(r"XDI option .*miss, layout .*INFO 000237BC", dsd), "XDI fallback missing")
    for ids in (("237B4", "13862E", "13862F"), ("237BA", "13862B", "13862C", "13862D")):
        require(any((f"-> INFO RNAM {i.zfill(8)} text=P{i}-{token}" if mode == "wheel" else
                     f"XDI fields {i.zfill(8)} prompt=P{i}-{token} response=R{i}-{token}") in dsd
                    for i in ids), "Translation missing")
    require(all(f"{prefix}-{token}" not in dsd for prefix in ("P237BC", "R237BC", "P237B6")),
            "Rejected translation used")
    return {"run": token, "started_ns": start, "scope": mode, "menu": menu, "sha256": hashes,
            "logs": {p.name: digest(p) for p in run.glob("*.log")}}


def main(config, desktop=False, mode=""):
    cfg = json.loads(config.read_text(encoding="utf8"))
    lab, profile = check_lab(cfg)
    check_idle()
    docs, source = Path(cfg["documents"]), Path(cfg["source"])
    token = secrets.token_hex(8)
    run = lab / "runs" / token
    run.mkdir()
    print("Evidence:", run, flush=True)
    before = snapshot(source, docs)
    (run / "before.json").write_text(json.dumps(before, indent=2), encoding="utf8")
    try:
        started = time.time_ns()
        build(run)
        check_idle()
        check_lab(cfg)
        hashes = stage(lab, profile, run, token, started, mode, source)
        start, _, _ = launch(lab, docs, run, token, Path(cfg["game"]), desktop)
        summary = (dialogue_result(run, token, hashes, start, mode) if mode
                   else evaluate(run, token, profile, hashes, start))
    except Exception as error:
        (run / "failed.txt").write_text(str(error), encoding="utf8")
        raise
    finally:
        after = snapshot(source, docs)
        (run / "after.json").write_text(json.dumps(after, indent=2), encoding="utf8")
        require(before == after, "Original configuration or saves changed. See the two manifests.")
    (run / "passed.json").write_text(json.dumps(summary, indent=2), encoding="utf8")
    print("PASS", token)
    return run / "passed.json"


def last_line(text, marker):
    lines = [line for line in text.splitlines() if marker in line]
    return lines[-1].split("] ", 3)[-1] if lines else None


def experiment(config, arm, repeat):
    """Quit while Takahashi's dialogue is open, `repeat` times. Exit codes are results, not failures."""
    cfg = json.loads(config.read_text(encoding="utf8"))
    lab, profile = check_lab(cfg)
    check_idle()
    docs, source, game = Path(cfg["documents"]), Path(cfg["source"]), Path(cfg["game"])
    mode, names = ("crash", NAMES) if arm == "dsd" else ("crash-nodsd", ("DSDGameProbe",))
    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")
    summary = OUT / f"crash-{arm}-{stamp}.json"
    binaries = lab / "runs" / f"build-{stamp}-{arm}"
    binaries.mkdir()
    print("Build:", binaries, flush=True)
    started = time.time_ns()
    build(binaries)
    records = []

    def save():
        summary.write_text(json.dumps(records, indent=2), encoding="utf8")

    for attempt in range(1, repeat + 1):
        token = secrets.token_hex(8)
        run = lab / "runs" / token
        run.mkdir()
        before = snapshot(source, docs)
        (run / "before.json").write_text(json.dumps(before, indent=2), encoding="utf8")
        try:
            check_idle()
            check_lab(cfg)
            hashes = stage(lab, profile, run, token, started, mode, source, binaries, names)
            _, status, mo_status = launch(lab, docs, run, token, game, False, strict=False)
            probe_log = run / "DSDGameProbe.log"
            require(probe_log.is_file(), "Missing probe log")
            probe = probe_log.read_text(encoding="utf8", errors="replace")
            fault = run / "DSDGameProbe.fault.txt"
            first = None
            if fault.is_file():
                first = next((line for line in fault.read_text(encoding="ascii", errors="replace").splitlines()
                              if line.startswith("FAULT")), None)
            records.append({
                "attempt": attempt, "run": token, "arm": arm, "dll_sha256": hashes,
                "fallout4_exit": status,
                "fallout4_exit_hex": None if status is None else f"0x{status & 0xFFFFFFFF:08X}",
                "mo2_exit": mo_status, "result": last_line(probe, "RESULT"), "last_step": last_line(probe, "STEP"),
                "recorder_armed": "ARMED_FAULT_RECORDER" in probe,
                "fault_file": fault.is_file(), "first_fault": first,
                "dump": (run / "DSDGameProbe.dmp").is_file(),
            })
            save()
            r = records[-1]
            print(f"[{arm} {attempt}/{repeat}] {token} exit {r['fallout4_exit_hex']} mo2 {mo_status} "
                  f"{r['result']} | {first or 'no fault recorded'}", flush=True)
        except Exception as error:
            (run / "failed.txt").write_text(str(error), encoding="utf8")
            records.append({"attempt": attempt, "run": token, "arm": arm, "error": str(error)})
            save()
            raise
        finally:
            after = snapshot(source, docs)
            (run / "after.json").write_text(json.dumps(after, indent=2), encoding="utf8")
            require(before == after, "Original configuration or saves changed. See the two manifests.")
    print("Summary:", summary)
    return summary


if __name__ == "__main__":
    import argparse
    parser = argparse.ArgumentParser()
    parser.add_argument("--config", type=Path, default=OUT / "game-lab.json")
    parser.add_argument("--observe", action="store_true", help="Wait for an external MO2 desktop launch")
    parser.add_argument("--dialogue", choices=["wheel", "wheel-release", "xdi"], default="")
    parser.add_argument("--crash", choices=["dsd", "nodsd"], help="Quit during dialogue; record exit codes")
    parser.add_argument("--repeat", type=int, default=5)
    parser.add_argument("--diagnostic", action="append", default=[],
                        choices=["DSD_TRACE_LOOKS", "DSD_TRACE_PERSISTENT"], help="Build a diagnostic DSD")
    args = parser.parse_args()
    DEFINES.update({name: "ON" for name in args.diagnostic})
    if args.crash:
        experiment(args.config, args.crash, args.repeat)
    else:
        main(args.config, args.observe, args.dialogue)
