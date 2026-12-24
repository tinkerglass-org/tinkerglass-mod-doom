# Changelog

Changes from 0.8.0 on. The mod id is `doom` from the next release; before it was `maxde_doom`.

## Unreleased

### Added

- Experimental **RC3** controls for the DJI FPV Remote Controller 3, based on PR #10 (which hooks DJI's UI): the right stick walks and turns, the left stick strafes, C1 pauses, Shutter/Record fires, Pause/RTH uses and the dial changes weapon. Doom reads the controller's radio frames instead (see below). Not tested on goggles yet.
- The Motion 3 is now read from its radio frames (about 200 a second): trigger lever, Back button, joystick, wheel turns and click, and its yaw. The joystick and wheel used to come from DJI's `wheel_keys` input device, which depends on a state in DJI's UI process and was seen to stop. Doom copies the frames from DJI's radio process with `ptrace`, which is a new way of touching DJI's processes. If that is not possible, the joystick, wheel turns and the wheel click still come from `wheel_keys`, but there is no fire, no Back and no Motion aim (the Motion 3 is only recognized once its stick mode is 6 and its throttle has been seen at rest, so an RC3 in another mode is ignored with a log line).
- Stereo 3D (experimental, off by default). Each eye is drawn from its own camera position across VOP0 and VOP1, and the weapon converges between them. **Stereo 3D**, **Eye Separation** and **Eye Order** are options in the app. The 3D output is only set up once Stereo 3D is turned on. DJI's AR overlay service (the Motion controller's cursor and AR home) is stopped while Doom runs, because it scrambles the 3D picture.
- A double tap on Back jumps. A queued jump is dropped while dead, right after a teleport, during demos and when a level loads. Two presses count as a double tap by when they happened, not when they were read, and presses during a level's wipe do not count.

### Fixed

- The melt wipe into the first level shows again at start-up (lost in 0.10.0).
- A Motion 3 that is switched off and on again no longer turns the view, and a quick tap on an RC3 button is no longer missed.
- Motion aim ignores an unrecognized controller and keeps the last aim when frames stop. Changing Controls while a stick or radio input is held no longer leaves a movement key stuck. A quick Shutter tap confirms in menus and fires in play. Back keeps the time it went down when it is polled late (level wipe).
- Recenter (pause menu, and the Motion 3's wheel click) works as in VR: the view turns back to the forward direction and where you point becomes straight ahead; it used to change nothing you could see. A **Recentered** message shows. The controller's yaw is taken from just before the click.
- Motion aim uses the controller's own yaw instead of the AR cursor: it no longer gets more sensitive away from the centre, and full turns work. At Sensitivity 5 it is 1:1, and the dead zone is gone.
- Head and Motion aim no longer turns too far when the game falls behind, for example in heavy scenes.
- The view is no longer turned back to the old direction after a level load or a teleport.

### Changed

- The menus no longer list Controls, Sensitivity, Stereo 3D, Eye Separation and Eye Order. Set them in the app or `core.settings`; a running game takes the changes over within half a second.
- The mod id is `doom` instead of `maxde_doom`. Settings, an uploaded Full WAD and saved games of an install under the old id are not carried over, because they live in the old id's data directory: upload the WAD again, and copy `.savegame/` from `/data/vendor/tinkerglass/data/maxde_doom` to `/data/vendor/tinkerglass/data/doom` if you want your saves.
- To upgrade, remove the old mod and add the new one in one step: `.\tg mod apply --bundle=<core-only zip> --remove=maxde_doom <this repository's URL>` (see docs/mods.md in tinkerglass), or remove Doom in the app and add it again. The app's update does not accept the changed id, and installing `doom` alone leaves `maxde_doom` on the goggles.
- The view renders at 60 Hz while the game logic stays at 35 Hz, so head pitch follows the head between tics.
- The use tap lasts 120 ms, so a 60 Hz read cannot miss it.
- The mod no longer scans the input devices during play, which removes periodic hitches. A controller that disconnects is still looked for again; one that connects after the game started is found when the pause menu opens.
- Built against tinkerglass SDK 1.9.0 or newer, Doom turns off the toolkit's own Motion 3 input, which would deliver every input twice.

## 0.9.0 — 2026-12-11

### Fixed

- A tap on the use button opens doors and switches. The use key was pressed and released in the same tic, so Doom never saw it. The press now lasts one tic.
- A direction no longer stays active after the stick has moved on, and no longer ignores its next press. The stick reports one direction at a time and sends no release when it goes from one direction straight to another. The mod reads it that way and writes the missing release itself.
- Walking and strafing together works by pushing forward and sliding sideways. Going back to forward ends the strafe, and the middle ends both.

### Added

- The Doom card in the tinkerglass app has a **Full WAD** field. A `doom.wad` you own (registered or Ultimate), `doom2.wad`, `plutonia.wad` or `tnt.wad` replaces the shareware. The app stores the upload as `iwad.wad`. TNT and Plutonia are recognized by the lumps `REDTNT2` and `CAMO1`.
- A WAD you own can also take the place of `doom1.wad` in the mod folder before installing. The file keeps that name, and the engine goes by its content: a file with `MAP01` and no `E1M1` is a Doom II game.
- RC Motion 3 support with the drone off. The controller shows up as input devices on the goggles (`wheel_keys`, `ext_touch`, `ext_key`); the mod finds them by name.
- Motion 3 joystick walks and strafes (diagonals work). Trigger fires. Dial changes weapon. One of its buttons acts as Back (tap = use, hold = pause).
- Aim by tilting the Motion 3 left/right (the AR cursor stream; up/down tilt is ignored, like Stick). Experimental: a dead zone and smoothing reduce jitter when holding still; tracking can still drift. **Controls** offers Head, Motion and Stick. Stick / joystick left–right strafes in every mode except Stick, where it turns.
- Recenter also zeros Motion 3 aim when that mode is in use. Sensitivity applies to head and to Motion tilt.
- Menus accept the Motion 3 joystick, dial, trigger and Back the same way as the goggles stick and buttons.

### Changed

- The stick click fires. Back uses doors and switches with a tap and opens the pause menu when held. In 0.8.0 the two buttons were the other way round.
- The project is named tinkerglass-doom.
- The README is rewritten as plain steps, with the Windows commands first. A RAM try (`.\tg dev push`) is the test before `.\tg install maxde_doom`. Uninstalling tinkerglass removes the mod.
- The README warns that a double-tap into DJI's camera view breaks the picture until the goggles reboot.

### Notes

- A local tinkerglass change (not part of this mod repo) extends `core.display`'s key filter so Motion 3 keys and trigger clicks do not reach the hidden DJI UI behind Doom. Use `.\tg dev push` from a checkout that includes that change. Without it, the mod still reads the controller, but a trigger click can hit the menu behind the game.

## 0.8.0 — 2026-12-04

### Added

- Doom on the DJI Goggles 3, as a tinkerglass mod. Tested on firmware `01.00.1600`.
- Head aiming is the default. The stick walks and strafes. Stick mode turns and walks, with no strafe.
- A short stick click uses doors and switches. Holding it opens the pause menu. Back fires while held.
- Shareware `doom1.wad` (Knee-Deep in the Dead) is installed with the mod. There is no sound.
- Menus and the README are in English. The mod is a normal install, not an experiment: `.\tg install maxde_doom` keeps it after a reboot.
