# Unattended Fallout 4 test

From the development checkout use `python tools/verify.py --game`. For just the game
scenario use `python tools/game/run.py`. The default offline suite never starts MO2.
Only the lab build includes DSDGameProbe. Keep that DLL out of releases.

## Local setup

1. Use an interactive Windows desktop, Steam already signed in, Python 3.11+, pywin32,
   psutil, VS 2022 and the dependencies described in the root README. Close the game
   and MO2 first. The launcher uses the Windows desktop to start MO2 with its own
   process job. This has been exercised with MO2 2.5.2 and Fallout 4 AE 1.11.240.
2. For a **new** lab only, prepare `out/game-lab.json` using the fields below.
   Use an existing portable source with a trusted F4SE installation, clean stock
   Data folder, local profile settings and local saves. Use a fresh sibling directory.
3. Run `python tools/game/setup.py` once. It copies MO2 program files and the profile
   INIs, creates a fresh mod list, imports the matching Address Library and writes
   a configuration marker. It refuses an existing destination. Do not add personal
   mods, saves or directory overrides to the lab.

```json
{
  "source": "C:/Games/YourModlist",
  "lab": "C:/Games/DSD-Lab",
  "game": "C:/Games/YourModlist/Stock Game",
  "library": "C:/Games/YourModlist/mods/Address Library/F4SE/Plugins",
  "template": "YourProfile",
  "documents": "C:/Users/YourAccount/Documents/My Games/Fallout4",
  "version": "1-11-240-0"
}
```

## What a pass means

The runner builds fresh DLLs into a unique run directory and verifies the staged
file hashes. It activates a single test mod and Address Library in the DSD Lab profile.
The probe requires both that run's marker and a one-use event from the runner.

The probe reads game fields directly. It checks a bottlecap translation, attempts a
player rename with bEnablePlayerRef disabled, enters QASmoke, creates a Codsworth
reference, saves and loads. It checks the conditional name inside and moves to
SanctuaryExt. There it stays 20 s and waits for activator 0023AD18 to take its
outdoor name: only the Commonwealth persistent cell lists those references, so only
the persistent cache can reach them. After 6 s it places Faneuil Hall sign 001DE6F6,
a second conditional target with no reference near Sanctuary, and waits for its base to
take its outdoor name. It then checks the original Codsworth name,
reloads and checks the indoor name again. The runner requires a fresh local save,
both load events, a scan pause before each save load with no tick until the load
ends, the activator renamed within 3 s, the placed sign renamed within 2.5 s, a
persistent cache hit rate of at least 90% over steady ticks (the DLL's cumulative
totals; load and table refreshes are not counted), and a successful game exit.
A kept tick checks only the cached candidates; a refresh walks every worldspace
persistent cell (~60k references). The activator check proves the cache reaches
references no loaded cell lists; those references are cached at the load. The
placed sign shows that a reference created at runtime is found within a tick: it
sits in a loaded cell.

Known limit: a new target reference that only a persistent cell lists, created
after the last refresh, waits for the 60 s refresh. No lab route has produced one.
The 60 s refresh stays for that case.

Run `python tools/game/run.py --diagnostic DSD_TRACE_PERSISTENT` for a longer
route through Sanctuary, Drumlin Diner and Diamond City. Each site must show
a distinct outdoor cell, at least four samples and a tick that kept the cache.
A second traversal checks for missed eligible targets with 3D outside loaded
lists. The reported scan time includes loaded-list tracking and excludes that
second traversal. See `persistent_cache.survey` in `passed.json`.

The runner compares the original MO2 profiles, settings, monitored DSD mods,
Documents INIs and save directories against their pre-run hashes. Shared F4SE log
files change during play. The lab archives previous logs under `runs/<id>/previous`.

The combined command produces `out/runs/<id>/verified.json` for offline checks and
`game.json` pointing to the corresponding lab `runs/<id>/passed.json`. A nonzero exit
or missing result is a failure. Use the printed run paths for diagnostics.
Artifacts and saves accumulate by design. A successful probe covers these game
fields and transitions only. HUD rendering, other runtimes and long-session
stability need separate coverage.

## Conditional dialogue

Run `python tools/verify.py --game --dialogue` for offline checks followed by the
save/load test, vanilla wheel and XDI. The dialogue runs require an English game
profile and a compatible copy of XDI under `<source>/mods/Extended Dialogue Interface`.
The runner copies XDI.esm, XDI - Main.ba2 and F4SE/Plugins/XDI.dll into the XDI
test mod only. The lab rewrites its own plugins.txt for each launch.

Each dialogue run enters QASmoke, travels to Takahashi and starts scene 00017C71.
Two options should take conditional translations. The sarcastic choice keeps its
original text. The question uses DIAL FULL on the wheel and keeps its original
XDI prompt with a translated NAM1 response. The separate probe samples visible
Scaleform text fields on the movie's enterFrame callback, with positive alpha
on the path. It requires four correct choices together in at least two samples.
See `menu` in each result for the sample count and last set of labels.
This covers the English four-choice fixture. It cannot verify pixel rendering,
occlusion, clipping or other menu layouts.

The wheel and XDI debug runs also check DSD's trace. Reaching the 192-entry
trace limit fails the run. The `wheel-release` run keeps bEnableDebugLog off,
checks all four displayed labels, and checks the first hit and miss diagnostics.
The probe leaves the conversation and returns to QASmoke before quitting.
An earlier test that quit directly during dialogue exited with 0xC0000005.
The normal exit test does not establish the cause of that crash.

The offline evidence directory contains `wheel.json`, `wheel-release.json` and `xdi.json`
after the corresponding checks pass. For a single diagnostic launch use
`python tools/game/run.py --dialogue wheel` (or `wheel-release`, `xdi`).
