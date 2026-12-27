# Time Crisis: Project Titan in VR (Windows, SteamVR)

Start SteamVR, then double-click `Play Time Crisis VR.cmd` in the folder above.
It starts the game and the VR view, and closes the game when you leave VR.
There is no command window: messages come as normal boxes, and closing the game's own window ends
both. To see what it reports, run `py vr\start.py`, or read `vr\tcvr_log.txt`.

## Controls (Steam Frame controllers)

| Do this | Right hand | Left hand |
| --- | --- | --- |
| Shoot (the pistol moves to the hand that fires) | Trigger | Trigger |
| Leave cover while held | Grip or A | Grip or D-pad down |
| Recentre | Y | D-pad up |
| Laser on/off | B or thumbstick click | D-pad right |
| Options (pauses the game) | Menu | View |
| Menus: move the choice (GunCon A and B) | A and X | D-pad down and left |

In the options: stick up/down picks a line, left/right changes it, trigger
or A selects, a stick click restores that line's default.

"Really duck" makes standing up leave cover and dropping 20 cm take cover.
Recentre while standing to set your height. The buttons still work too.

## Saving the game

Open the options, pick a slot (1 to 3) at "Save slot", then "Save game". It saves the exact moment you are in. Another day, wait for the first film or title, open the options and choose "Load game". Replacing a save, or leaving a running game, asks for a second trigger pull. The files are in `saves`. Changing `gte.cpp` or the generated game code makes old saves unusable.

## Start, opening film and continues

- `start.py` skips the PlayStation start-up screen (`--set video.fast_boot=true`). The game window started on its own still shows it.
- The opening film is made for a flat screen (the TV is a frame in front of a set), so it plays on the big screen. The game's scene number at 0x8007D774 is 6 then (0 = title, 1 to 5 = stages); see `vrs_film`.
- Continues never run out while "Unlimited continues" is on in the options (it is at first). Off, the game's own count comes back: the counter at 0x8007D408 is kept at 9 (`gl_vr_scene_state_service`).

## Aiming and scenery

A shot goes to the spot the laser is on, wherever you stand and wherever the
game's own camera looks. Walls stop shots. Soldiers who are already falling
cannot be hit again, as in the original.

The game only draws the bit of the stage its TV picture can show. The VR version
adds the rest of the area from the game's own data, and continues the sea below
you, which the game leaves empty.

The game's flat shot spark is left out (`is_spark` in `tcvr.c`): it sits on the game's picture, not where the laser ends. The game also drops faces smaller than a pixel, which took parts off distant soldiers through the wide lens; the exact facing test (`pgxp_set_culling`) is on while the VR view runs.

The burst on a hit is moved to where the laser met the body (`vrs_burst` in `gl_vr_scene.inc`); the game itself puts it at the joint of the limb that was hit.

## Smooth motion

The game makes 30 pictures a second and the headset shows 120, so the viewer draws the ones in between. It does not estimate: with every picture the game hands over its exact camera and how each limb moved (`cam` and `VrsMotion` in `vr_scene.h`). Each corner is matched to its 3D point by exact depth. Things without either (smoke, bullets) still use the estimate in `frame_gen.c`.

## Files

- `tcvr.py` the SteamVR loop, controllers and options; `start.py` the launcher
- `tcvr.c`, `tcvr.dll` drawing; `build.ps1` rebuilds the DLL
- `tcvr_settings.json` saved options; `tcvr_log.txt` what happened last time
- game side: `psxrecomp/runtime/src/gl_vr_scene.inc` and `include/vr_scene.h`;
  `rebuild.ps1` in the folder above rebuilds the game
- credits: `NOTICE.md`
