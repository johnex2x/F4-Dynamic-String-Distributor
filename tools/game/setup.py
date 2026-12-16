"""Prepare a private portable MO2 install. The original instance is read-only."""
import json
from pathlib import Path
import shutil
import sys

ROOT = Path(__file__).resolve().parents[2]
CONFIG = ROOT / "out/game-lab.json"


def setup(config):
    source, lab, game = (Path(config[k]).resolve() for k in ("source", "lab", "game"))
    if (source == lab or lab in source.parents or source in lab.parents
            or not (source / "portable.txt").is_file() or not (game / "f4se_loader.exe").is_file()):
        raise ValueError("A portable source and a separate destination are required")
    lab.mkdir(parents=True, exist_ok=False)
    for file in source.iterdir():
        if file.suffix.lower() == ".dll" or file.name in ("portable.txt", "ModOrganizer.exe",
                "usvfs_proxy_x64.exe", "usvfs_proxy_x86.exe", "helper.exe", "QtWebEngineProcess.exe", "nxmhandler.exe"):
            shutil.copy2(file, lab / file.name)
    for folder in ("dlls", "platforms", "translations", "stylesheets", "plugins", "resources", "loot", "qml"):
        shutil.copytree(source / folder, lab / folder)
    for folder in ("profiles", "overwrite", "mods", "downloads", "logs", "runs"):
        (lab / folder).mkdir()
    profile = lab / "profiles/DSD Lab"
    (profile / "saves").mkdir(parents=True)
    template = source / "profiles" / config["template"]
    for name in ("fallout4.ini", "fallout4prefs.ini", "fallout4custom.ini", "settings.ini", "initweaks.ini"):
        text = (template / name).read_text(encoding="utf-8-sig")
        settings = {"bAlwaysActive":1, "bSaveGameOnQuitToMainMenu":0, "bAllowScriptedAutosave":0,
                    "bAllowScriptedForceSave":0, "bDisableAutoSave":1, "bSaveOnPause":0, "bSaveOnWait":0,
                    "bSaveOnRest":0, "bSaveOnTravel":0, "bFull Screen":0, "bBorderless":0,
                    "iSize H":720, "iSize W":1280, "bGamepadEnable":0, "sStartingConsoleCommand":""}
        lines = []
        for line in text.splitlines():
            key = line.partition("=")[0]
            lines.append(f"{key}={settings[key]}" if key in settings else line)
        (profile / name).write_text("\n".join(lines) + "\n", encoding="utf8")
    for name in ("plugins.txt", "archives.txt", "loadorder.txt", "lockedorder.txt", "modlist.txt"):
        (profile / name).write_text("", encoding="utf8")
    library = lab / "mods/DSD Address Library/F4SE/Plugins"
    library.mkdir(parents=True)
    shutil.copy2(Path(config["library"]) / f"version-{config['version']}.bin", library)
    gamepath = str(game).replace("\\", "\\\\")
    ini = f"""[General]
gameName=Fallout 4
gamePath=@ByteArray({gamepath})
selected_profile=@ByteArray(DSD Lab)
version=2.5.2

[PluginPersistance]
Python%20Proxy\\tryInit=false

[customExecutables]
size=1
1\\arguments=
1\\binary={game.as_posix()}/f4se_loader.exe
1\\hide=false
1\\ownicon=true
1\\steamAppID=
1\\title=F4SE
1\\toolbar=false
1\\workingDirectory={game.as_posix()}

[Settings]
language=en
offline_mode=true
check_for_updates=false
autocheck_update_install=false
profile_local_inis=true
profile_local_saves=true
profile_archive_invalidation=true
force_enable_core_files=true
lock_gui=true
download_directory={lab.as_posix()}/downloads
"""
    (lab / "ModOrganizer.ini").write_text(ini, encoding="utf8")
    (lab / "DSD-LAB.json").write_text(json.dumps(config, indent=2), encoding="utf8")
    print("Prepared", profile)


if __name__ == "__main__":
    setup(json.loads((Path(sys.argv[1]) if len(sys.argv) > 1 else CONFIG).read_text(encoding="utf8")))
