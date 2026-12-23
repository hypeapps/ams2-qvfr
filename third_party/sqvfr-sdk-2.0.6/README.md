# Sim-QVFR mod SDK

Everything you need to build a game mod for Sim-QVFR: one DLL per game that tells Sim-QVFR's core how that game draws,
so the core can give it quad-view foveated rendering (QVFR) and everything built on it.

This README is the workflow, start to finish. **Then read [AGENTS.md](AGENTS.md):** what a mod is for, the rule for
how it may touch a game, and what to fill in for each feature. It is written for coding agents and people alike.

Questions, and bugs in the core or this SDK: [github.com/Williem3/Sim-QVFR/issues](https://github.com/Williem3/Sim-QVFR/issues).

> Mods came with Sim-QVFR **2.0.0**. The mod ABI, version 1, is frozen: a mod you build now keeps loading
> in later Sim-QVFR releases. New services are only ever added at the end; rebuild to use them.

## What's here

| Path | What it is |
| --- | --- |
| `AGENTS.md` | The rules and the feature guide (`CLAUDE.md` points to it) |
| `LICENSE` | The SDK's licence: MIT |
| `include/mod_api.h` | The C contract between the core and a mod, every entry explained (SDK zip only) |
| `include/mod.hpp` | A header-only C++ wrapper: derive from `sqvfr::Mod`, override what your game does (SDK zip only) |
| `include/mod_status.hpp` | Optional, header-only: live status lines on your Mod settings card, `sqvfr::Status` (SDK zip only) |
| `include/mod_multi_view.hpp` | Optional, header-only: the names and maths for multi-view on D3D11 (AGENTS.md section 2; SDK zip only) |
| `include/openxr/` | Khronos' OpenXR headers (`licenses\`), for the demo game (SDK zip only) |
| `cmake/SqvfrMod.cmake` | `sqvfr_add_mod()`: builds the DLL and the zip players add |
| `schemas/` | JSON schemas for `mod.json`, `settings.json` and `layout.json` |
| `templates/.github/ISSUE_TEMPLATE/sqvfr-report.yml` | The issue form for your repository: players' reports from the launcher arrive filled in (section 9) |
| `examples/hello/` | The smallest mod: it reads its settings and logs a line. The start for your own game (section 3) |
| `examples/demo-game/` | A small open VR "game" of our own (OpenXR + D3D11), to try a whole mod on |
| `examples/demo-mod/` | A whole mod for it: the game added, recognised, and given QVFR at a fixed size |
| `tools/make-dev-release.ps1` | Puts a release zip into a local stand-in for your GitHub releases, to try an update first (section 8) |
| `symbols/` | The debug symbols of the release this SDK came with: the layer, the launcher, Sim-QVFR's own mods (SDK zip only) |
| `VERSION` | The SDK's version, stamped into each mod's `mod.json` (SDK zip only) |

The rows marked "SDK zip only" come in `sqvfr-sdk-<version>.zip` (section 1). In the Sim-QVFR repository the headers
are in `src/mod_api/` and `third_party/openxr/`; the examples find them there.

## 1. Install Sim-QVFR and get the SDK

1. From Sim-QVFR's [GitHub releases](https://github.com/Williem3/Sim-QVFR/releases), take the newest release, 2.0.0 or
   later: the installer (`sim-qvfr-setup-<version>.exe`) or the zip (`sim-qvfr-<version>.zip`, unzipped to a folder of
   its own). Either works for mod work; the `sim-qvfr.ini` the sections below name is beside the launcher in both.
2. From the same release, take `sqvfr-sdk-<version>.zip`: this folder. Use the SDK of the release you test with: its
   headers and `symbols\` match that build exactly.

You also need Windows, Visual Studio 2022 or newer (the Build Tools are enough, with the C++ workload) and CMake 3.21 or
newer. A VR headset and its OpenXR runtime (SteamVR, Pimax, Varjo...) to test.

Run the commands below from the SDK folder (the one with this README), in any terminal: CMake finds Visual Studio by
itself. They use CMake's Visual Studio generator, its default on Windows (`-A x64`; the `Release\` folders); with
Ninja, add `-DCMAKE_BUILD_TYPE=Release`.

## 2. Try the demo first (15 minutes)

The demo game and its mod are the whole path on a game whose every line is open: a mod that adds a game to the
launcher, recognises it, and gives it QVFR at a fixed size.

```
cmake -S examples/demo-game -B build-game -A x64
cmake --build build-game --config Release
cmake -S examples/demo-mod -B build-mod -A x64
cmake --build build-mod --config Release --target sqvfr_mod_zip_demo
```

1. Copy `build-game\Release\SqvfrDemoGame.exe` to a folder of its own (for example `C:\Games\SqvfrDemo\`).
2. Drop `build-mod\sqvfr-mod-sqvfr-demo-0.1.0.zip` on the launcher window and confirm. In **Settings > Mods**, press
   **Approve** on "Demo game mod (SDK example)".
3. The rail now has **DEMO** (its teal colour and icon come from `mod.json`). Its Game tab opens with the mod's card:
   "Mod by Sim-QVFR SDK, v0.1.0" and the source link. **Launch checks** says the game isn't found (Steam doesn't know
   it): **Choose folder…** and pick the folder from step 1.
4. Press **Launch DEMO** with the headset on: rows of coloured cubes in front of you on a grey floor, a sharp box with a
   magenta frame in the middle of each eye (the focus view) and a softer periphery around it. **R** puts the scene in
   front of you again; **Ctrl+Alt+Q** quits (both work from any window: the game has no window of its own). The game's
   log (**Game › Get help › Open logs folder**) has the mod's lines (`demo mod: eye passes recognised...`), and
   `SqvfrDemoGame.log` beside the exe the game's own (its views, FOVs and swapchain).
5. On the Game tab's **Mod settings** card: set **Focus views** to **Drawn** (no frame) or **Empty** (the focus views
   left blank, to see where they go) and launch again. That card is the mod's `settings.json`: a toggle, a choice and a
   slider.

Read `examples/demo-mod/demo_mod.cpp` next: about 300 lines, every step commented.

## 3. Make your own mod

1. **Check your game is free:** not one of the games Sim-QVFR has (AGENTS.md section 1, with their ids and exes).
2. **Copy an example** to a folder of your own: `examples/hello` to start (the ladder's rungs 1 and 2: your game
   listed, your mod's line in its log), then `examples/demo-mod`'s way from rung 3 (QVFR drawn). Then change:
   - in `mod.json`: your own `id` (a-z, 0-9, `_`, `-`; not one of AGENTS.md section 1's mod ids), `name`, `author`,
     `version`, `dll` (`sim-qvfr-<id>.dll`), `source` and `license` (section 7), and in `games` your game's entry in
     place of the example's (AGENTS.md section 7: its `id`, `exe`, Steam folder and app id, `accent` and `icon`).
     `hello` names ATS and ETS2, games Sim-QVFR has: there only its settings show, and its DLL never loads;
   - in `CMakeLists.txt`: `include(...)` pointed at this SDK, for example
     `include(C:/sqvfr-sdk/cmake/SqvfrMod.cmake)`, and the target's name (`sqvfr_add_mod(<name> ...)`). The id and
     version come from `mod.json`;
   - in the code: the game id it checks and builds its table for (the demo's `"sqvfr-demo"`, twice);
   - from a copy of the demo: delete its `updates` block (it points at Sim-QVFR's releases; section 8 has yours).
3. **Build it and make the zip:**
   ```
   cmake -S . -B build -A x64
   cmake --build build --config Release --target sqvfr_mod_zip_<name>
   ```
   `<name>` is the first argument of `sqvfr_add_mod` in your `CMakeLists.txt`. This writes
   `build/sqvfr-mod-<id>-<version>.zip`, and `build/mods/Release/<id>/` (the mod folder as it installs).
4. **Add it** (drop the zip on the launcher, or **Settings > Mods > Add a mod…**) and **approve it** in **Settings >
   Mods**. Approval covers this exact file, so each rebuild needs approving again: use developer mode (next section)
   while you work.
5. **Climb the ladder** (AGENTS.md section 4), one rung per launch: the game listed and started; your mod's line in its
   log (`<Sim-QVFR>\games\<game id>\logs\session-*.log`); QVFR at a fixed size; then the rest.

## 4. Developer mode: no approval after each rebuild

Point Sim-QVFR at your build folder: in the `sim-qvfr.ini` beside the launcher, under `[mods]`, set

```
developer_mode=1
developer_folder=C:\path\to\your\mod\build\mods\Release
```

(the folder that holds your mod's folder, `<id>\` with its DLL and `mod.json`, as `sqvfr_add_mod` builds it). The mods
there then load without approval, so each rebuild runs at the next launch; you don't add the zip at all: their games
show in the rail from the developer folder. The launcher's **Settings > Mods** says **Developer mode is on** and lists
them under **Developer folder**.

Developer mode is for your own machine only: it is off until you set it in the ini, the launcher says so while it is
on (never set it for a player, and never ship an ini with it), mods from the
developer folder never run while a game's anti-cheat is active (whatever their signature or Allow online), and they're
still labelled third-party in the logs and reports. Set `developer_mode=0` when you're done.

## 5. Settings and your game's look

- **Settings** (`settings.json`, schema `schemas/settings.schema.json`): up to 64 entries. Values: a **toggle**, a
  **choice** of 2 to 8 options (more than 4: a pop-up button on the card), a **slider** (`min`, `max`, `step`, `default`, an optional `unit`; at most 1000 steps)
  or a **number** typed in exactly (`min`, `max`, an optional `step`, `unit` and `"integer": true`; no step limit).
  Around them: a **section** (a heading and description over the entries after it, collapsible), a **preset** (2 to 4
  options that each set several settings at once; the card shows Custom when the values match none), a **text**
  (static words, or with `"status": true` a live line your mod writes: `mod_status.hpp`) and an **image** (a PNG of
  your mod's folder, up to 512 KB and 1024 x 1024, with a caption). Any entry can have a `tooltip`, and `show_if` /
  `enable_if` on another setting's value (`equals`, `not_equals`, `in`, `above`, `below`). They show on your games'
  Game tab (**Mod settings**) and, in a game your mod adds, in the headset menu; they're saved in `[mod_<id>]` of
  `sim-qvfr.ini`, and your mod reads them with `sqvfr::setting_on`, `sqvfr::setting_choice`, `sqvfr::setting_float` and
  `sqvfr::setting_int` (`mod.hpp`): read at the start, a change applies at the next launch; read again now and then
  (once a second, never per draw), headset-menu changes apply live. A mod sees only its own. A preset isn't stored:
  read the settings it sets. The demo mod's `settings.json` uses every type.
- **Your game's own tabs** (`layout.json`, schema `schemas/layout.schema.json`, in `sqvfr_add_mod`'s `FILES` as the
  demo has it; only for a game your mod adds): up to
  five tabs between Overview and Game, each named and marked by you (a shape and a colour), each a list of cards: Sim-QVFR's own by id
  (`{"core": "resolution"}`, shown only where your `features` offer them) and your `settings.json` sections by their
  `id` (`{"mod": "look"}`). Overview and the Game tab (launch checks, racing online, getting help, CPU, diagnostics,
  layers) stay Sim-QVFR's on every game, and a community mod's "Mod by" card leads your first tab. The demo mod's
  `layout.json` makes Look, Diagnostics and Comfort; Sim-QVFR's own mods' `layout.json` reproduce the standard Picture and
  Headset tabs. A card the launcher can't place is left out, and your mod's Details > Technical details say why.
- **Settings for a game you don't add** (ATS, LMU...): each `section` names its `"tab"` (`picture`, `headset` or
  `game`, the default) and shows there as a card of its own, headed **From <your mod>**. It can't change or hide
  Sim-QVFR's own settings.
- **Your game's look** (`mod.json`'s game entry): `name` and `short` (the rail), `accent` (`"#rrggbb"`, its colour
  until the player picks one) and `icon` (a PNG in your mod's folder, up to 1024 x 1024 and 1 MB). Once your mod is
  approved, your game is in the rail even when Steam doesn't find it; its Game tab opens with your mod's card (the icon,
  "Mod by <author>, v<version>", your source link).

## 6. When it crashes: Sim-QVFR's or yours?

A crash inside your mod's own code or hooks is yours to fix. The SDK's `symbols\` folder tells the two apart: it has
the debug symbols (public symbols: function names, no source) of the release the SDK came with, at each binary's path
in the package (`symbols\layer\sim-qvfr.pdb` for `layer\sim-qvfr.dll`, `symbols\sim-qvfr-launcher.pdb`,
`symbols\mods\<id>\` for Sim-QVFR's own mods).

- **In a debugger** (Visual Studio, WinDbg) attached to the game: add the SDK's `symbols\` folders to the symbol path
  (Visual Studio: Tools > Options > Debugging > Symbols; WinDbg: `.sympath+ <sdk>\symbols\layer` and so on). Frames in
  `sim-qvfr.dll` then show Sim-QVFR's function names; frames in your DLL use your own PDB.
- **From a crash dump** (the game's own, or a Windows minidump): open it in WinDbg with the same symbol path and run
  `!analyze -v`. The faulting module says whose it is: `sim-qvfr-<your id>.dll` is yours, `sim-qvfr.dll` (or one of
  Sim-QVFR's own mods) is ours, so report it to Sim-QVFR with the dump, your mod's name and version, and the session
  log.
- The symbols match one release exactly. Use the SDK from the same release as the Sim-QVFR you test with.

What Sim-QVFR does about it (and what your players see):

- **The core's calls into your mod are guarded.** A fault in one of your table's entries, or in a callback you gave the
  host table (D3D11 observers, marker names, the hang watch), is stopped: the log says
  `mod: <id> faulted in <entry> (exception 0x... at <module>+0x...)`, your mod is turned off for the rest of that
  session, and the game runs on without it. A C++ exception leaving your entry is a fault too: catch your own. Your
  hooks into the game are not guarded: a fault there crashes the game.
- **A crash is attributed.** After a crash the launcher reads the dump (the game's crash reporter's, or Windows'
  LocalDumps) or Windows' crash record, and the faulting module decides: in your DLL, the launcher tells players the
  crash was in your mod, by you, and to report it at your mod.json `source` link. In `sim-qvfr.dll` (even when your mod
  called it) it stays Sim-QVFR's. Anywhere else (the game, a driver) nobody is blamed. Report an issue's details name
  the last crash's module and mod (id, version, author, link).
- **Safe mode.** After two crashes in a row with a community mod loaded, the launcher offers players one launch
  without it (that game only). A clean run clears the count. Sim-QVFR's own mods are never left out.

## 7. Open source, and shipping it

- **Mods are open source.** `mod.json` must link your source code (`source`: an https link to the repository) and name
  its licence (`license`: an SPDX id such as `MIT`), or the launcher refuses the mod. Pick any licence: the SDK is
  MIT (`LICENSE`), so its headers and examples can go into your mod's repository; the Sim-QVFR core itself stays
  under the PolyForm Noncommercial License. Players see the link (**View
  source**) before they add it and on your game's card. The repository holds everything needed to build the DLL you
  ship: keep that promise, players and reviewers rely on it.
- **Public files hold how the game draws** (AGENTS.md section 2): exe hashes, shader checksums, pass patterns,
  OpenXR sizes. A mod flagged `patchesGameCode` may also hold how it patches the game: byte patterns (signatures),
  addresses and memory offsets. Never anything about an anti-cheat.
- **Publish the zip** as a release of your repository. Players drop it on the launcher, then approve it.
- Optional: put a `SHA256.txt` in the zip (`<sha256>  <file>` per line, for every other file), so a damaged download
  is refused. `sqvfr_add_mod` doesn't make one yet. To add one, build, then make the zip yourself in PowerShell from
  your mod folder (`build\mods\Release\<id>`), and delete `SHA256.txt` there before the next build:
  ```
  Get-ChildItem -File | Where-Object Name -ne 'SHA256.txt' | ForEach-Object { "$((Get-FileHash $_.FullName -Algorithm SHA256).Hash.ToLower())  $($_.Name)" } | Set-Content SHA256.txt -Encoding ascii
  Compress-Archive -Path * -DestinationPath ..\..\..\sqvfr-mod-<id>-<version>.zip -Force
  ```

## 8. Publishing updates

Players update your mod from **Settings > Mods**: **Check for Updates**, then **Install** on your mod's Updates row
(the version it replaces is kept: **Go back**). For that, your `mod.json` names where your releases are:

```json
"version": "0.2.0",
"updates": { "repo": "you/mymod", "asset": "sqvfr-mod-mymod-*.zip", "prerelease": false }
```

- `repo`: your GitHub repository (`owner/name`). The launcher reads its releases and downloads only from them.
- `asset`: your release zip's name, with one `*` for the version: `sqvfr-mod-mymod-*.zip` matches
  `sqvfr-mod-mymod-0.2.0.zip`, version 0.2.0. Always the zip `sqvfr_mod_zip_<name>` makes
  (`sqvfr-mod-<id>-<version>.zip`), never a bare DLL.
- `prerelease`: true if your GitHub pre-releases count too.
- `minSimQvfr` (optional): the oldest Sim-QVFR your mod needs, when it uses a service added after ABI 1 froze, as
  plain release numbers (`2.0.0`, never a suffix). An older Sim-QVFR won't install the update, and tells
  the player to update Sim-QVFR first.
- `keepFiles` (optional): files players add to your mod's folder themselves (a DLL you may not ship, such as
  `nvngx_dlssnr.dll`), as plain names or with `*` wildcards (`"*.cfg"`), up to 16. An update, or **Go back**, copies
  them over from the folder it replaces when the new one has none of that name; your own files (`mod.json`,
  `SHA256.txt`, `settings.json`, `layout.json`, your DLL) never are. A kept file that Windows could load as code (a DLL)
  counts for the online rule like any other in your folder (section 9): unsigned by you, your mod doesn't run online.

To release: raise `version` in `mod.json`, build the zip, and publish a GitHub release of that repository with the zip
as an asset, named by your pattern. The launcher compares versions by their numbers, so 0.10.0 is newer than 0.9.0.

What players see: the update is checked against GitHub's SHA-256 of the zip and against your zip's `SHA256.txt` when
it has one (put one in). An updated DLL needs their approval again, unless you sign it with the same certificate as
the version they approved: then it keeps their approval, Allow online included. Unsigned, it is approved again each
time, and never runs online.

**Try an update before publishing it** (developer mode). This SDK's `tools\make-dev-release.ps1` puts your
zip into a local stand-in for your GitHub releases:

```
powershell -ExecutionPolicy Bypass -File tools\make-dev-release.ps1 -Zip build\sqvfr-mod-mymod-0.2.0.zip -Repo you/mymod -Folder C:\sqvfr-dev-releases
```

Then in `sim-qvfr.ini`, under `[mods]`: `developer_mode=1` and `developer_releases=C:\sqvfr-dev-releases`. Add your
previous version's zip to the launcher (Add a mod…) and approve it: **Check for Updates** now finds 0.2.0 in that
folder, and **Install** takes it from there, checked as a real update is. The demo mod names a repository too, so you
can try it with the demo's own zip.

## 9. Online play and signing

- **Online, with the game's anti-cheat.** While a game's anti-cheat runs (a process its `antiCheat` names, or a
  well-known anti-cheat such as EasyAntiCheat or BattlEye that started the game), Sim-QVFR stays off and only logs,
  unless the player starts
  the game with it: that needs the game's anti-cheat bootstrapper in `mod.json` (`antiCheatStart`, the file beside
  the exe that starts the game protected, as Steam does) and the player's **Run with anti-cheat** for that game on its
  Game tab (Online racing; each game has its own, off for a game a mod adds until the player turns it on). In that
  launch your mod runs only when all of these hold, checked at every launch:
  - the DLL carries a valid Authenticode signature of **your own** code-signing certificate (never Sim-QVFR's: a copy
    of one of Sim-QVFR's signed DLLs in a community mod's folder is refused);
  - the player turned on **Allow online** for it in **Settings > Mods** (with the ban-risk warning);
  - it doesn't declare `patchesGameCode`, and its `mod.json` can be read;
  - it is the file the player approved, or an update signed with the same certificate (same author: it keeps the
    approval and Allow online; anything else is approved again);
  - every other file in its folder that Windows could load as code (a DLL, or any file starting with `MZ`) is signed
    with the same certificate (Windows loads a mod's imports from its folder: an online mod is one DLL, or all signed
    by you);
  - it isn't from the developer folder.

  Otherwise it doesn't load, the core only logs, and the log names the rule that stopped it. The core judges a launch
  online whenever it can't be sure it isn't: your game started any way but the launcher's own direct start (from
  Steam, say), or a well-known anti-cheat running anywhere on the PC (another game's, an always-on service: that only
  makes the online rules apply, it doesn't switch Sim-QVFR off). And if an anti-cheat is running by the time the VR
  session starts though your mod loaded offline, the core checks your mod against the online rules again: one that
  fails them is turned off, QVFR with it, and the headset shows "Sim-QVFR is off"; hooks your mod set itself stay
  until the game restarts, so the log tells the player to restart before playing online. Offline, no
  signature is needed: approval is enough. Without `antiCheatStart`, your game never runs your mod while its
  anti-cheat runs.
- **Not checked yet:** whether your certificate was revoked (the game's process doesn't go online to ask), and that
  the approvals in `sim-qvfr.ini` were made in the launcher (a program running as the player can write that file).
- Sim-QVFR's own signature never covers your mod: logs and reports label it "third-party".
- **A mod that patches game code or memory says so**: `"patchesGameCode": true` in `mod.json` (AGENTS.md section 2).
  Patching (hooks on the game's functions, writes to its memory, offsets into its data) is your choice; the flag is
  required for it in every game. Players
  see a **Patches game code** pill and confirm it when they approve the mod; it **never** runs while a game's
  anti-cheat is active, signed or not, and can't be allowed online; it is never listed as verified. Leaving the flag
  out of a mod that does patch the game's code or memory misleads players: don't.
- **An experimental mod can say so** (2.0.2 and later): `"experimental": true` in `mod.json` puts an
  **Experimental** pill on it in Settings > Mods and an Experimental chip on its game's card. A marker only; older
  launchers ignore it, so say it in `description` too if it matters.
- **Players' reports go to you.** On the game your mod adds, Get help > Report an issue… opens a new issue in your
  repository (mod.json `"issues"`: `repo`, default your source's; `template`, your form; `fields`, your form's ids for
  ours), its fields filled in, and saves the logs as a zip for the player to drag in. Copy
  `templates/.github/ISSUE_TEMPLATE/sqvfr-report.yml` into your repository's `.github/ISSUE_TEMPLATE/` and set
  `"issues": { "template": "sqvfr-report.yml" }` (the form must be on your default branch: the launcher checks, and
  falls back to a plain issue); without a form, the issue's body is filled in instead. A crash the launcher finds in Sim-QVFR's own core goes to Sim-QVFR, and the player is told why.
- Online play with any mod is at the player's own risk: anti-cheats may act on any tool in the game's process. Say so
  on your mod's page.
