# Time Crisis: Project Titan in VR

Play the PlayStation game *Time Crisis: Project Titan* from inside its world, on Windows with SteamVR.
The pistol is in your hand, a shot goes where the laser points, and you can really duck behind cover.

It is built on [the PC port of the game by alexbeavs-ps1-ports](https://github.com/alexbeavs-ps1-ports/time-crisis-project-titan-recomp)
(version 0.1.1), which is included here, so you don't need to download that separately.
**There is no game and no BIOS in here, and nothing made from them.** You need your own copy of both, and setup
builds the game from them on your PC.

## What you need

- Windows 10 or 11 (64-bit), SteamVR, and a VR headset
- Your own disc image of Time Crisis: Project Titan (USA, SLUS-01336), as CUE/BIN or CHD
- Your own PlayStation BIOS dump, SCPH-1001 (USA)
- [Python](https://www.python.org/downloads/) 3.10 or newer, 64-bit, with the "py" launcher
- About 5 GB of free space, and internet the first time (setup downloads a compiler)

It was made and played with a Steam Frame, and the controller buttons are only set up for the Steam Frame
controllers. With other controllers, set the buttons yourself in SteamVR (Settings, Controllers, Manage
Controller Bindings) while the game runs. That has not been tried.

## Set it up

1. Download the `time-crisis-project-titan-vr` ZIP from the [latest release](https://github.com/jim2011/time-crisis-project-titan-vr/releases/latest)
   and unpack it into a folder with a short path, such as `C:\Games\tc-vr`.
2. Double-click **Set up Time Crisis VR.cmd**. Choose your disc image, then your BIOS.
3. Wait. Setup checks both files, downloads a compiler into the same folder, turns the game into source code and builds it.
   That takes several minutes. At the end there is a shortcut on your desktop.
4. Start SteamVR, then open **Time Crisis Project Titan VR** on the desktop.

If setup stops half way, start it again: finished steps are quick. Without the file windows:

```powershell
powershell -ExecutionPolicy Bypass -File setup.ps1 -Disc "D:\my disc.cue" -Bios "D:\SCPH1001.BIN"
```

Everything stays in that folder, except the desktop shortcut and the small Python package `openvr`.
If you move the folder, run setup again.

Controls, options, saving and how it works: [vr/README.md](vr/README.md).

## Changing it

After a change, run `rebuild.ps1` for the game or `vr\build.ps1` for the VR drawing. The Python files need no build.

What was added to or changed in the port:

- `vr` the VR view: SteamVR, controllers and options (Python), and drawing for each eye (C)
- `psxrecomp\runtime`: `gl_vr_scene.inc`, `gl_stereo_pair.inc` and `vr_scene.h` are new.
  `gpu.c`, `gpu_gl_renderer.c`, `frame_gen.c` and `main.cpp` are changed to hand the scene to the VR view.
  `cdrom.c` is changed so that a repeated CD Play does not restart the music
- `CMakeLists.txt` is changed to keep the depth of each corner (`PGXP`)
- `setup.ps1`, `rebuild.ps1` and the two `.cmd` files set it up, build it and start it
- Left out: the port's own setup program, some pictures in its documentation, and test logs

## If something goes wrong

- "is not the SCPH-1001 (USA) BIOS": setup only works with that exact BIOS (SHA-256 `71af94d1...1e99d3`).
- The disc is refused: it has to be the USA version, as a complete dump (22 tracks).
- The VR view stops: look in `vr\tcvr_log.txt`.
- Never post your disc image, BIOS, the `generated` folder, a built game or a save (a save holds the game's memory).

## Licence and credits

Free to use, change and share for noncommercial purposes: [PolyForm Noncommercial 1.0.0](LICENSE).

- The port: alexbeavs-ps1-ports (PolyForm Noncommercial 1.0.0; notices in
  [licenses/upstream-THIRD_PARTY_NOTICES.md](licenses/upstream-THIRD_PARTY_NOTICES.md))
- `psxrecomp`: [PSXRecomp](https://github.com/mstan/psxrecomp), copyright 2026 Matthew Stanley, with the changes listed
  above, under [psxrecomp/LICENSE](psxrecomp/LICENSE) and [psxrecomp/PERMISSIONS.md](psxrecomp/PERMISSIONS.md)
- `recomp-ui`: [recomp-ui](https://github.com/RetroPortingToolKit/recomp-ui) (MIT)
- `offline-deps/libwebp`: Google (BSD-3-Clause). Other libraries keep their licences in their own folders
- The VR features follow [DR-89/time-crisis-vr](https://github.com/DR-89/time-crisis-vr) (MIT). The pistol models
  are by Martoscar (CC BY 4.0) and FireWarden (CC0): [vr/NOTICE.md](vr/NOTICE.md)

Developed with AI assistance. *Time Crisis* and *Project Titan* belong to their owners; this is an unofficial fan
project with no connection to them.
