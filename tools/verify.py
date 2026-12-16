"""Unattended verification. --game and --dialogue start the isolated MO2 lab."""
import argparse
from collections import Counter
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import time
import uuid
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "out"
BUILD = OUT / "verify"
RUN = OUT / "runs" / (datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ-") + uuid.uuid4().hex[:8])


def fixture(key, candidates, suffix=""):
    paths = [Path(os.environ[key])] if os.environ.get(key) else candidates
    for path in paths:
        candidate = path / suffix if suffix else path
        if candidate.is_file():
            os.environ[key] = str(path.resolve())
            return candidate
    raise RuntimeError(f"Missing fixture. Set {key}. No tests may be skipped.")


def run(args, log, timeout=900):
    with (RUN / log).open("xb") as output:
        subprocess.run(args, cwd=ROOT, stdin=subprocess.DEVNULL, stdout=output,
                       stderr=subprocess.STDOUT, check=True, timeout=timeout)


def fingerprint(path):
    with path.open("rb") as f:
        return {"bytes": path.stat().st_size, "sha256": hashlib.file_digest(f, "sha256").hexdigest()}


def verify():
    root = fixture("DSD_TRANSLATION_ROOT", [p / "F4SE/Plugins/DynamicStringDistributor"
                   for p in (ROOT, *ROOT.parents)], "Fallout4.esm/Fallout4.json")
    esm = fixture("DSD_FALLOUT4_ESM",
                  [Path(f"{drive}:/{library}/steamapps/common/Fallout 4/Data/Fallout4.esm")
                   for drive in "CDEFGHIJKLMNOPQRSTUVWXYZ" for library in
                   ("Games", "SteamLibrary", "Program Files (x86)/Steam", "Steam")])
    replay = ROOT / ".scratch/phaseF/test-1.1.0/zz_DSD_ConditionTest.json"
    fixtures = [root, esm]
    labels = {}  # artifact key for files whose name alone is not unique (every game is Fallout4.exe)
    if replay.is_file() or "DSD_REPLAY_JSON" in os.environ:
        fixtures.append(fixture("DSD_REPLAY_JSON", [replay]))
    else:
        print("No local Phase F JSON. Using the built-in three-row replay.", flush=True)
    deps = ROOT / "build/vcpkg_installed"
    if not (deps / "x64-windows-static-md/include").is_dir():
        raise RuntimeError("Configure the vs2022 preset once to prepare vcpkg dependencies.")
    started = time.time_ns()
    run(["cmake", "--preset", "vs2022", "-B", BUILD, "-DDSD_BUILD_TESTS=ON",
         "-DDSD_TRACE_LOOKS=OFF", "-DVCPKG_MANIFEST_INSTALL=OFF",
         f"-DVCPKG_INSTALLED_DIR={deps.as_posix()}",
         f"-DCMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE={RUN.as_posix()}"], "configure.log")
    run(["cmake", "--build", BUILD, "--config", "Release", "--parallel", "3"], "build.log")
    exe = RUN / "dsd_tests.exe"
    binaries = [exe, RUN / "DynamicStringDistributor.dll", RUN / "MenuRefCountFix.dll"]
    for path in binaries:
        if path.stat().st_mtime_ns < started or not path.stat().st_size:
            raise RuntimeError(f"Stale or empty binary {path}")
    run([exe, "--list-tests", "-r", "xml"], "catalog.xml", 30)
    catalog = ET.parse(RUN / "catalog.xml")
    expected = Counter(node.text for node in catalog.findall("TestCase/Name"))
    source = {p.name for p in (ROOT / "tests").glob("*.cpp")}
    registered = {Path(node.text).name for node in catalog.findall("TestCase/SourceInfo/File")}
    if not expected or source != registered:
        raise RuntimeError(f"Empty catalog or unregistered test files: {source ^ registered}")
    test_start = time.time_ns()
    result = RUN / "tests.xml"
    run([exe, "--rng-seed", "1729", "-r", "console", "-r", f"xml::out={result}"], "tests.log", 240)
    if result.stat().st_mtime_ns < test_start:
        raise RuntimeError("Stale test result")
    report = ET.parse(result)
    cases = report.findall("TestCase")
    totals = report.find("OverallResultsCases")
    if (Counter(case.get("name") for case in cases) != expected
            or int(totals.get("successes")) != len(cases)
            or any(int(totals.get(key)) for key in ("failures", "expectedFailures", "skips"))
            or any(case.find("OverallResult").get("success") != "true"
                   or case.find("OverallResult").get("skips") != "0" for case in cases)):
        raise RuntimeError("Incomplete or skipped suite")
    runtime = OUT / "runtime-fixtures.json"
    compatibility = None
    if runtime.is_file() or "DSD_RUNTIME_FIXTURES" in os.environ:
        config = fixture("DSD_RUNTIME_FIXTURES", [runtime])
        run([sys.executable, ROOT / "tools/check_runtime.py", config], "compatibility.json", 120)
        compatibility = json.loads((RUN / "compatibility.json").read_text(encoding="utf8"))
        spec = json.loads(config.read_text(encoding="utf8"))
        fixtures.extend([config, ROOT / "src/AeHookBytes.h", RUN / "compatibility.json"])
        for version, game in spec["versions"].items():
            fixtures.extend([Path(game), Path(spec["library"]) / f"version-{version}.bin"])
            labels[Path(game)] = f"{version}/{Path(game).name}"
        print(f"Static checks: {len(compatibility)} runtimes, "
              f"{sum(c['signature_checks'] for c in compatibility.values())} AE signatures")
    else:
        print("No runtime fixture configuration. Executable compatibility was not checked.")
    artifacts = {}
    for path in [*fixtures, *binaries, result]:
        key = labels.get(path, path.name)
        if key in artifacts:
            raise RuntimeError(f"Two evidence files share the key {key}")
        artifacts[key] = fingerprint(path)
    summary = {"scope": "offline only", "compatibility": compatibility, "cases": len(cases), "skips": 0,
               "properties": sum("[property]" in c.get("tags") for c in cases),
               "integration": sum("[integration]" in c.get("tags") for c in cases),
               "assertions": int(report.find("OverallResults").get("successes")),
               "artifacts": artifacts}
    (RUN / "verified.json").write_text(json.dumps(summary, indent=2), encoding="utf8")
    print((RUN / "tests.log").read_text(encoding="utf8", errors="replace"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--game", action="store_true", help="Follow offline checks with the local AE game test")
    parser.add_argument("--dialogue", action="store_true", help="Test the vanilla wheel and XDI in separate AE launches")
    options = parser.parse_args()
    RUN.mkdir(parents=True)
    print(f"Evidence: {RUN}", flush=True)
    try:
        verify()
        modes = [""] if options.game else []
        if options.dialogue:
            modes.extend(["wheel", "wheel-release", "xdi"])
        for mode in modes:
            from game.run import main as test_game
            evidence = test_game(OUT / "game-lab.json", mode=mode)
            (RUN / ((mode or "game") + ".json")).write_text(json.dumps({
                "result": str(evidence), **fingerprint(evidence)
            }, indent=2), encoding="utf8")
    except Exception as error:
        (RUN / "failed.txt").write_text(str(error), encoding="utf8")
        sys.exit(f"BLOCKED: {error}. See {RUN}")
