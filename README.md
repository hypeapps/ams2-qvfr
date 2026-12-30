# AMS2 QVFR

![QuadView: quad views foveated rendering for Automobilista 2](.github/banner.png)

**Experimental** quad views foveated rendering for Automobilista 2 in VR.

The game renders each eye in two parts: the whole field of view at a lower pixel density (the *outer* view) and a
small area where you look at full density (the *focus* view). The mod blends them into one image before it goes to
the headset. You see a sharp image where you look, and the game renders far fewer pixels: with the Balanced preset
and eye tracking, about 37% of a full render. 

That gives you headroom for higher settings or a steadier frame rate.

- **Eye tracking.** The focus follows your gaze on headsets with eye tracking. Without it, the focus stays in the
  centre of the view (no eye tracking headset needed!)
- **NVIDIA DLSS and AMD FSR.** Replace the game's TAA with DLAA or DLSS Super Resolution on NVIDIA RTX graphics
  cards, or with AMD FSR on others.
- **NVIDIA DLSS5** neural rendering - rework the light and materials of the image.
- **Frame generation.** an extra frame between two frames of the game, for PCs that cannot hold the
  headset's refresh rate.
- **OpenXR or OpenVR.** Works with SteamVR, Pimax Play, Meta and Varjo Base, and on Linux with Proton.
- [Sim-QVFR](#sim-qvfr-mod-080-beta-only) integration

> [!NOTE]
> **This tool will always be free and open source, with no subscriptions, memberships or donations.
You can support the project by testing and sending logs.**

## Install

1. Download `ams2-qvfr-<version>.zip` of the latest release from
   [Releases](https://github.com/hypeapps/ams2-qvfr/releases/latest).
2. In Steam, right-click Automobilista 2, then choose **Manage** and **Browse local files**. Steam opens the folder with
   `AMS2.exe`.
3. Copy `x64\openvr_api.dll` from that folder to a safe place outside the game folder (backup).
4. Extract the zip into the folder with `AMS2.exe` and confirm overwriting `x64\openvr_api.dll`.
5. Change the settings in the settings app, `x64\qvfr\qvfr_config.exe`. The mod's files are not code-signed. On the
   first start, Windows SmartScreen may show a warning. Some antivirus programs may flag or quarantine `qvfr_config.exe`
   or `x64\openvr_api.dll` as a false positive. If that happens, restore the file and add an exception.
6. The mod uses the OpenXR VR API by default, with the OpenComposite that comes with the mod. To use OpenVR instead, open
   the **Settings** page of the settings app and change **VR API**. Details are in the section
   [OpenXR or OpenVR](#openxr-or-openvr) below.
7. Start the game as usual.

Everything the mod needs is in `x64\qvfr\`.

**Update.** Extract a new version the same way. Your `x64\qvfr\qvfr.ini` stays as it is.

**Repair.** When Steam verifies or updates the game files, it puts back its own `x64\openvr_api.dll` and the mod stops
loading. To fix it, open the **Files** page of the settings app and click **Repair**.

**Uninstall.** Open the **Files** page of the settings app and click **Turn the mod off**, which puts the Valve DLL back.
Then delete `x64\qvfr`. You can also let Steam verify the game files and then delete `x64\qvfr`.

**Linux.** With Steam Play (Proton), open the settings app from a terminal in the game folder with
`bash x64/qvfr/qvfr_config.sh`. The script finds AMS2's Proton prefix and starts the app with the wine of the Proton
build that runs the game. Start AMS2 once through Steam first. Close the app before you start the game, because Proton
waits for it to end.

## Settings

**The mod makes its own quad views inside the game.** It does not ask the VR runtime for quad views. Runtime quad views,
such as mbucchia's Quad-Views-Foveated layer, Pimax quad views or the ones of VectorXR, have no effect on AMS2, and you
do not need to change them. VectorXR's other functions do reach AMS2, see [Compatibility notes](#compatibility-notes).

The settings app is `x64\qvfr\qvfr_config.exe`. It has these pages:

- **Settings** has quad views on or off, the VR API, eye tracking, Multi-View Rendering (MVR),
  [frame generation](#frame-generation), tweaks and the debug options. **Tweaks** turns some of the mod's speed-ups
  and image fixes on or off while the game runs. Eye tracking includes the time the focus waits when the
  tracker loses your eyes, a switch that shows your gaze and the focus edges in the game, and the focus position.
- **Resolution** shows a to-scale preview of the left eye with the pixels the game renders, the presets, every size
  and the [sharpening](#sharpening) of the focus.
- **DLSS and FSR** has [NVIDIA DLSS](#nvidia-dlaa-and-dlss-super-resolution) or [AMD FSR](#amd-fsr), and
  [NVIDIA DLSS5](#nvidia-dlss5), on or off and their options.
- **Overlays** sets up the [performance overlay](#performance-overlay) in the headset (right Ctrl + F3), the size of
  the [settings panel](#mod-settings-overlay) (right Ctrl + F2) and the shortcuts of both.
- **Status** lists the problems found at the last game start and what the mod detected, such as the headset, the
  runtime and eye tracking.
- **Files** checks the mod's files, repairs the mod or turns it off.
- **Log** shows the last log.

## OpenXR or OpenVR

Choose the VR API on the **Settings** page of the settings app, or set `[runtime] path` in `qvfr.ini` to `openxr` or
`openvr`. The change applies at the next game start.

- **OpenXR** is the default. The game goes through OpenComposite to the OpenXR runtime active in your system, such as
  SteamVR, Pimax Play, Meta or Varjo Base. OpenComposite comes with the mod in `x64\qvfr\opencomposite\`. The mod never
  changes which runtime is active. Eye tracking comes from the runtime's `XR_EXT_eye_gaze_interaction`. A small OpenXR
  layer of the mod reads it, and only the game process loads that layer. To use your own OpenComposite build, set
  `[runtime] opencomposite=` to its full path.
- **OpenVR** connects the game to SteamVR through the Valve DLL in `x64\qvfr\openvr\`. Eye tracking comes from what
  SteamVR gives games. We tested it with the Pimax Dream Air.

## NVIDIA DLAA and DLSS Super Resolution

NVIDIA DLSS replaces the game's temporal anti-aliasing, TAA. The mod gives DLSS the game's own motion vectors, which
include the cars and wheels, and the game's depth and camera jitter. It runs DLSS for each of the four views. The DLSS
file, `nvngx_dlss.dll`, comes with the mod in `x64\qvfr\`.

- **Requirements.** You need an NVIDIA RTX graphics card. For other cards, see [AMD FSR](#amd-fsr). In the game's graphics options, turn **TAA on and MSAA off**.
  Without them, the game keeps its own anti-aliasing.
- **Turn it on.** Open the **DLSS and FSR** page of the settings app and turn on **DLSS or FSR**. Then restart the game.
  DLSS is off by default and starts in the DLAA mode.
- **Mode.** DLAA renders at 100% and does not upscale. It gives calmer edges and a sharper image than the game's TAA.
  With Super Resolution, the game renders fewer pixels and DLSS upscales them to the size of each view. The Super
  Resolution modes are Quality at 67%, Balanced at 58%, Performance at 50% and Ultra performance at 33%. You choose a
  mode under **Focus** for the focus and under **Periphery** for the outer view. With quad views off, you choose one
  mode for the whole image. In a game started with DLSS, a new mode applies while you drive, with a short hitch. After a
  start in DLAA, the first upscaling mode takes a moment longer. With quad views off, it needs a game restart instead.
- **Preset.** DLSS has five models: F, J, K, L and M. You choose one for the focus, K by default, and one for the outer
  view, F by default.
- **Exposure.** DLSS measures the exposure itself, which keeps moving cars free of trails at night. With preset K, lights
  and glowing parts of the cockpit look a little dimmer; preset L keeps them brighter. `[dlaa] exposure_scale` in
  `qvfr.ini` scales the exposure, and values below 1 keep more of the lights' brightness.
- **Displays and mirrors.** DLSS leaves trails behind changing digits. The mod therefore draws the dashboard displays a
  second time at the full output size, after DLSS or FSR, so digits stay sharp at every quality level. Mirrors and warning
  lights take the current frame. This works with and without quad views. In quad views it applies to the focus area; the
  outer view keeps DLSS there. **Remove trails on displays and mirrors** under **Tweaks** on the **Settings** page turns it off.
- **Comparing.** The **Rendering** tab of the settings in the headset (right Ctrl + F2) switches between DLSS and the
  game's TAA while you drive, in a game started with DLSS.
- The **Status** page shows whether DLSS ran at the last game start, and if not, why.

## NVIDIA DLSS5

DLSS5 is NVIDIA's neural rendering model. It reworks the light and materials of the finished image, in the focus and
in the outer view. It works on the DLSS image and uses its motion vectors and depth. Turning DLSS5 on also turns DLSS
on, and turning DLSS off also turns DLSS5 off. DLSS5 runs with NVIDIA DLSS only: with AMD FSR its options are hidden and
it pauses, and it comes back with DLSS.

- **Requirements.** DLSS5 needs everything DLSS needs, and NVIDIA's model `nvngx_dlssnr.dll` in `x64\qvfr\`. The mod
  does not include the model. When the model is missing, the settings app shows a **Download** button under the DLSS5
  switch. You can also download it here: https://github.com/RankFTW/rhi-repo/releases/tag/dlssnr-310.9.16
- **Turn it on.** Open the **DLSS and FSR** page of the settings app and turn on **NVIDIA DLSS5**. DLSS5 is off by default.
  Its options are in the **DLSS5** card: intensity, style, preset, strength, local tone and structure, auto mask, and how
  the outer view goes through the model. For the outer view, you choose on or off, the resolution, the area, and
  evaluation together with the focus or separately.
- **Tuning in the headset.** With DLSS5 on, the settings in the headset (right Ctrl + F2) have a **DLSS5**
  tab with these options. Its **DLSS5** switch turns DLSS5 off and on again to compare. The tab also shows
  the frame rate, the CPU and GPU frame time, and the cost of DLSS5.
- **Cost.** DLSS5 takes about 4 ms of GPU time per frame on an RTX 5090, with the outer view at half resolution, which
  is the default.

## AMD FSR

On graphics cards without NVIDIA DLSS, the mod can replace the game's TAA with AMD FSR. It uses the same switch and the
same modes as DLSS, and the same image data from the game.

- **Experimental.** Tested FSR 3.1 in the game, on an NVIDIA RTX 5090 only. If you try it, please [send us your log](#issue-reporting).
- **Turn it on.** In the game's graphics options, turn **TAA on and MSAA off**. Open the **DLSS and FSR** page of the
  settings app, turn on **DLSS or FSR**, set **Upscaler** to **AMD FSR** and restart the game. The modes work as
  described above.
- **Version.** AMD's runtime chooses FSR 4 on the graphics cards it supports and FSR 3.1 on all others.
  `[dlaa] fsr_version=3` in `qvfr.ini` always takes FSR 3.1.
- **Sharpening.** FSR has its own sharpening, off by default. With FSR, its slider shows on the **DLSS and FSR** page and
  on the **Rendering** tab in the headset.  

## Frame generation

The mod can show a picture of its own between every two frames of the game. The game then renders 36 of the headset's 72
frames per second, and the headset still gets 72. It is for PCs that cannot hold the headset's refresh rate.

- **Experimental, and off by default.** A generated frame is a guess, so the image never looks as good as the full frame
  rate of the game itself. If your PC holds the refresh rate, leave it off.
- **Requirements.** Quad views and **TAA on** in the game. It works on both VR APIs (OpenXR, and OpenVR with
  SteamVR), with the game's own TAA, with DLSS and with FSR. It does not run together with the frame generation of VectorXR. On OpenVR it takes about 1.2GB of VRAM at
  6036 x 5056 pixels per eye, and SteamVR's motion smoothing is not needed.
- **Turn it on.** On the **Settings** page of the settings app, or on the **Frame generation** tab in the headset (right
  Ctrl + F2), then restart the game. In a game started with it you can switch between the modes, and to off, while you
  drive.
  - **Automatic** generates frames only while the game falls below the share of the refresh rate you set, and goes back
    when the game can hold it again.
  - **2x** always generates them.
- **NVIDIA optical flow** finds the motion of what the game gives none for, such as fences and the stickers on the
  windscreen. It needs an NVIDIA RTX graphics card. On other cards frame generation runs without it.

## Sharpening

The mod can sharpen the finished focus image, after DLSS, FSR, TAA or MSAA. Turn it on in the **Sharpening**
card on the **Resolution** page of the settings app or on the **Sharpening** tab in the headset, then choose its filter
and strength. It is off by default and changes while you drive.

- **LumaSharpen** sharpens brightness only and is the one to start with.
- **CAS** is AMD's Contrast Adaptive Sharpening. It sharpens less where the contrast is already high. At high strength it
  can draw a dotted pattern on fine meshes such as fences.
- **FXAA2** smooths jagged edges. It also softens fine detail and digits, so it helps least with DLSS or FSR on.
- **FXAA2 CAS** smooths the edges first and sharpens then.
- **Strength** is 25% by default.

It replaces the game's **TAA sharpening** and FSR's sharpening in the focus, so nothing is sharpened twice and you do not
have to change anything in the game. In the periphery both work as before. The mod also sharpens raindrops on the
windscreen, which the game's own sharpening leaves as they are.

It works with quad views only and leaves the outer view as it is. With Sim-QVFR, use its own **Sharpening** slider instead.

## In the headset overlays

This panel and the performance overlay below open only on track, in the garage or driving. In the game's menus their
hotkeys do nothing.

#### Mod settings overlay
**Right Ctrl + F2** opens a panel with the settings that work while the game runs. Changes show at once. To use other
keys for it or for the performance overlay, click **Change** under **Shortcuts in the game** on the **Overlays**
page of the settings app and press them, for example left Ctrl + F2. The arrow keys
choose and change an option. **Save to qvfr.ini** keeps them, and **Restore** takes them back to `qvfr.ini`.
Drag the panel by its top bar with the mouse to move it. It is back in its place at the next game start. The DLSS and FSR
options show only with TAA on in the game.
**Size** under **Settings panel (this panel)** on its **Overlays** tab makes the panel smaller or bigger, from 50% to
150%. The settings app has the same slider on its **Overlays** page, under **Settings in the headset**.

#### Performance overlay
**Right Ctrl + F3** shows or hides a panel that moves with your head, on both VR APIs. A tile shows the frame rate against
the headset's refresh rate in green, yellow or red. With frame generation it shows the game's rate and the one you get. The full overlay adds the average and the dropped frames on track since the
overlay opened (menus, loading and the first seconds on track do not count), the clock, and a GPU and a CPU column with the frame times and a graph of the last frames, the load, the
GPU's temperature and clock (NVIDIA, or AMD on Linux), video memory, memory, and the load of each processor core with the busiest one's, and the cost of DLSS and DLSS5 when they are on. 
The minimal one shows the frame rate and the GPU and CPU frame times, each with a small graph of the last frames.

## Sim-QVFR mod

The same quad views also come as a mod for [Sim-QVFR](https://github.com/Williem3/Sim-QVFR). Sim-QVFR then does the rest:
it puts the views together, follows your eyes, and gives you its performance overlay, its headset menu and its settings
in its launcher. This mod draws the four views in the game's own engine, as the standalone release does. It needs
Sim-QVFR 2.0.0 or newer.

**Install.**

1. Download `ams2-sim-qvfr-<version>.zip` from [Releases](https://github.com/hypeapps/ams2-qvfr/releases). Do
   not extract it into the game folder.
2. Drag and drop the zip on the Sim-QVFR launcher's window and approve the mod.
3. Sim-QVFR is OpenXR only, so the game's `x64\openvr_api.dll` has to hand the game over to it. Sim-QVFR 2.0.5 or
   newer checks this file in Launch checks:
   - **With the AMS2-QVFR standalone release 0.8.0-beta1 or newer installed:** nothing to do. Its `openvr_api.dll` hands
     the game to Sim-QVFR when you start it with **Launch**, and renders standalone mod when you start the game without
     Sim-QVFR.
   - **Without the AMS2-QVFR standalone release installed:** in Launch checks, click **Use the mod's file**. Sim-QVFR
     copies the mod's `openvr_api.dll` into the game's `x64` folder and keeps the game's own file beside it.
4. Start the game with **Launch** in the Sim-QVFR launcher.

**Settings.** The mod's settings are on Sim-QVFR's **Picture** tab. On the first start, the mod takes its upscaler,
DLSS and MVR settings from the standalone release's `qvfr.ini`. Sim-QVFR's colour correction (the **Colour** card) and
its focus sharpening (the **Sharpening** slider) work with this mod too. That sharpening adds to FSR's own sharpening.

**Update.** **Settings > Mods > Check for Updates**. 

**Uninstall.** **Settings > Mods > Remove Mod…**.

**Reporting a problem.** On the **Game** tab of Automobilista 2, **Get help > Report an issue…** opens an issue here
and saves the logs as a zip for you to attach.

## Requirements

- Automobilista 2 on Steam, in VR with DirectX 11, on 64-bit Windows 10 or 11.
- An OpenXR runtime, such as SteamVR, Pimax Play, Meta or Varjo Base, for the default OpenXR path. The OpenVR path needs
  SteamVR.
- Eye tracking is optional. Without it, you get fixed foveated rendering and the focus stays in the middle.
- MSAA or TAA in the game. MSAA has had the most testing. With TAA, the focus views keep their own TAA history.
- For DLSS: an NVIDIA RTX graphics card, and TAA on and MSAA off in the game.
- For AMD FSR: a DirectX 12 graphics card, and TAA on and MSAA off in the game.
- For frame generation: quad views, and TAA on and MSAA off in the game.
- For DLSS5: the same as for DLSS, and NVIDIA's model `nvngx_dlssnr.dll`, which the mod does not include.

## Compatibility notes

- **Pimax.** Turn off **Foveated rendering** in Pimax Play for AMS2. Its LibMagic does not work with AMS2, and the log
  warns about it.
- **Pimax's SteamVR driver and eye tracking.** With Pimax's own SteamVR driver, eye tracking works only on the OpenXR
  path. On the OpenVR path, the driver gives the game a wrong gaze and the focus does not follow your eyes. The mod warns
  about this at game start. Keep OpenXR as the VR API, which is the default, or use the CustomHeadsetOpenVR driver,
  which works on both paths.
- **OpenXR Toolkit.** On the OpenXR path, turn off Eye tracking, Foveated rendering and upscaling in the Toolkit for
  AMS2. If the game still closes at start with the OpenComposite error `XR_ERROR_ACTIONSETS_ALREADY_ATTACHED`, disable
  the Toolkit for AMS2. We have seen this error with some Toolkit forks. On the OpenVR path, the Toolkit does not work
  at all.
- **VectorXR.** On the OpenXR path, the picture can stutter with VectorXR on, even when the frame rate is fine. If it
  does, disable VectorXR and restart the game. The mod does not change VectorXR. It only shows a message box at the game
  start and a warning on the **Status** page of the settings app. Both stay away when **VectorXR Enabled** is off in
  VectorXR's settings. Its OpenXR layer then still loads into the game, but only passes the game's calls on. If the
  stutter stays, disable the VectorXR layer in VectorXR's **OpenXR Layers** settings and restart the game. **Don't show
  this again** in the message box stops the box; `[runtime] vectorxr_alert=1` in `qvfr.ini` brings it back.
- **Meta Link and Air Link.** AMS2 tries its Oculus mode before OpenVR. With the Meta software installed, the game can
  start in Oculus mode, where the mod does not load. A community workaround is a dummy `LibOVRRT64_1.dll` in the folder
  with `AMS2.exe`, from https://github.com/rodolZ80/bypass-oculus-detector. We have not tested it with this mod. The mod
  does not support Quest Pro eye tracking through Meta Link. Meta's PC runtime offers it only through its own
  extension, and the mod does not read that extension.

## Troubleshooting

Turn these options on in the **Debug** section of the **Settings** page:

- **Benchmark hotkey right Ctrl + F5.** It freezes the head pose and records the frame times. A 5 second countdown comes
  first, so keep your head still. Recording takes 30 seconds, with beeps at the start and the end. The results go to
  `x64\qvfr\bench\`.
- **Frame timing CSV for the whole session.** It records the same timings for the whole drive in `x64\qvfr\bench\`.
- **Show the gaze in the game**, in the Eye tracking section. It draws a white ring where you look. The focus edges show
  in red where the blend starts and in green where the image is fully sharp.
- **Screenshot hotkey right Ctrl + F4.** It saves the views of both eyes as PNG files in `x64\qvfr\shots\`.

Other hotkeys for testing, off by default, can be set in the `[debug]` and `[dlaa]` sections of `qvfr.ini`.

### Issue reporting

To report a problem, open an issue on GitHub: https://github.com/hypeapps/ams2-qvfr/issues. Please attach:

- the newest log from `x64\qvfr\logs\`, named `qvfr_<date>_<time>_AMS2AVX.log`. Drive for at least 20 seconds first,
  because the mod writes the block with what it detected after that time. Add `x64\qvfr\bench\` if you ran a benchmark.
- your headset, the VR API and the OpenXR runtime, and what you saw.

## License

AMS2 QVFR is licensed under the [PolyForm Noncommercial License 1.0.0](LICENSE.md). You can use, change and share it for
any noncommercial purpose. [THIRD_PARTY.md](THIRD_PARTY.md) lists the third-party software and its licenses. The mod
includes OpenComposite unmodified, under the GPLv3. THIRD_PARTY.md and `x64\qvfr\opencomposite\SOURCE.txt` link to its
source code. The mod includes NVIDIA DLSS unmodified, under the NVIDIA RTX SDKs License. The license text is in
`x64\qvfr\licenses\nvidia-rtx-sdks-LICENSE.txt`. The mod does not include NVIDIA's DLSS5 model, `nvngx_dlssnr.dll`.
NVIDIA and DLSS are trademarks of NVIDIA Corporation. NVIDIA does not sponsor or endorse this mod. The mod includes AMD's
FSR runtime unmodified, under AMD's license in `x64\qvfr\licenses\amd-fsr-sdk-LICENSE.md`. AMD and FSR are trademarks of
Advanced Micro Devices, Inc. AMD does not sponsor or endorse this mod.
