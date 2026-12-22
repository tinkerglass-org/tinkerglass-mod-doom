# tinkerglass-doom

Doom for the DJI Goggles 3. The game runs on the goggles themselves, with no PC and no video stream. It is a mod for [tinkerglass](https://github.com/tinkerglass-org/tinkerglass) and starts from the goggles' More menu as **Doom**.

- You aim by turning your head, by tilting an RC Motion 3, or with the stick.
- An RC Motion 3 or DJI FPV Remote Controller 3 can move, fire and change weapons.
- The shareware episode, Knee-Deep in the Dead, is included. If you own the full game, you can use your own WAD.
- Stereo 3D is an option (off by default): each eye gets its own view, with adjustable eye separation.
- There is no sound.

Version 0.9.0 was tested on Goggles 3 with firmware `01.00.1600`; this standalone packaging has not yet been validated on hardware. Changes are listed in [CHANGELOG.md](CHANGELOG.md).

## What you need

- DJI Goggles 3 with tinkerglass already installed.
- A tinkerglass checkout on your computer, with the tools tinkerglass needs: Node 24, pnpm, the Android NDK and adb.
- The goggles connected by USB, and the tinkerglass browser tab closed. The browser and the command line cannot use the connection at the same time.

On Windows, USB interface 4 of the goggles usually has no driver. Assign WinUSB to it with Zadig: Options, List All Devices, USB ID `2CA3 0020 04`, that interface only.

## Build and try

From a tinkerglass checkout, clone this repository into `mods-external` and build its standalone release:

```sh
git clone https://github.com/stv0g/tinkerglass-mod-doom.git mods-external/doom
./tg dev pack --dir=mods-external/doom
./tg dev push doom
```

The archive is `out/tinkerglass-mod.zip`. `dev push` installs into RAM; reboot or run `./tg dev push --undo` to restore the previous install. The build may warn about the size budget because the WAD is included.

## Install a release

Select the repository or release ZIP in the tinkerglass app, or use `tg mod plan` and `tg mod apply`. See the [marketplace instructions](https://github.com/stv0g/tinkerglass/blob/6df51d56263bd050396eed1b04d5a3affe6f17f9/docs/mods.md) for preview and confirmation. Remove the mod through the marketplace; uploaded IWAD data remains.

## Controls

### Goggles

| Input | What it does |
|---|---|
| Turn or tilt your head | Look around and aim (Head mode) |
| Stick up, down | Walk forward, backward |
| Stick left, right | Strafe, or turn in Stick mode (see Controls below) |
| Press the stick | Fire, for as long as you hold it |
| Back, short press | Use: open doors, flip switches |
| Back, double tap | Jump |
| Back, held | Pause menu |

To walk and strafe at once with the goggles stick, push it forward and then slide it sideways. Slide back to forward and the strafing stops. Let go and you stand still.

### RC Motion 3

Works with the drone off. Tilting the controller moves the same AR cursor the DJI menu uses; Doom reads that as aim. **Gesture aiming (tilt left/right) is experimental:** it works, but tracking can drift or feel uneven depending on how the cursor is centered.

| Input | What it does |
|---|---|
| Tilt left / right | Turn (Motion mode) |
| Joystick | Same as the goggles stick (walk / strafe, or turn in Stick mode) |
| Trigger | Fire, for as long as you hold it |
| Dial | Previous / next weapon |
| Button | Same as Back (tap = use, hold = pause) |

The Motion 3 joystick can hold two directions at once on a diagonal. Which physical button is which, and which way the dial goes for previous vs next weapon, depends on the controller; try both ways once.

### DJI FPV Remote Controller 3

Select **Controls → RC3** with the controller linked wirelessly to the goggles. Leave the aircraft off and unplug the controller's USB cable. **Radio connected** means Doom is receiving channel updates from the DJI interface. The wireless input module is experimental and specific to Goggles 3 firmware 01.00.1600.

| Input | Action |
|---|---|
| Right stick up/down | Walk forward/backward |
| Right stick left/right | Turn |
| Left stick left/right | Strafe |
| Gimbal dial | Previous/next weapon |
| C1 | Open the pause menu or resume |
| Shutter/Record | Fire or confirm a menu choice |
| Pause/RTH | Use a door or switch |

The throttle is ignored because it may not self-center. If updates stop for 350 ms, Doom releases radio movement. Start/Stop produced no distinct wireless input during testing. The experimental USB joystick mapping assigns Start/Stop to fire if the goggles expose the controller directly as a USB input device.

### Aim modes

**Controls** and **Sensitivity** (1–10) are options on the Doom card in the tinkerglass app (and in `core.settings`); the title screen sets episode and skill. Sensitivity applies to head aim and to Motion 3 tilt.

| Controls | Aim | Stick / joystick left–right |
|---|---|---|
| Head | Your head | Strafe |
| Motion | Tilt the Motion 3 left/right to turn (no up/down look) | Strafe |
| Stick | — | Turn |
| RC3 | — | Turn with the RC 3 stick |

The view can drift sideways over time. **Recenter** in the pause menu makes the direction you are facing (and the Motion 3 aim, if used) the new straight ahead.

In the menus, the stick or the Motion 3 joystick and dial select and change values. Pressing the stick or the trigger confirms. Back goes back. The pause menu has Continue, Recenter and Quit.

## Stereo 3D

Experimental, and off by default. **Stereo 3D** switches the goggles to their 3D display timing and draws one view per eye at 1280×720, scaled three times. **Eye Separation** sets the distance between the two cameras (4 is about 68 mm). **Eye Order** swaps the eyes if the depth looks inverted. All three are on the Doom card in the tinkerglass app and in `core.settings`, and take effect within half a second. If the 3D output cannot be set up, the game stays in 2D.

**Do not double-tap the goggles while Doom is open.** The double-tap opens DJI's camera view, which takes over the screen Doom draws on. The picture stays broken until you restart the goggles.

## Playing the full game

The included `doom1.wad` is the shareware version: episode 1 only. With a WAD file from a game you own, you can play the rest. These work:

- `doom.wad` (Doom, or The Ultimate Doom, which adds episode 4)
- `doom2.wad`
- `plutonia.wad`
- `tnt.wad`

To replace the bundled WAD, copy your WAD over `doom1.wad` in the mod folder, keeping the name `doom1.wad`, then rebuild and install the package. The game looks at what is in the file, not at its name. Restore the original file and reinstall to go back to shareware.

Alternatively, quit Doom and upload your WAD using the **Full WAD** field on the Doom card in the tinkerglass app, then open Doom again. An uploaded WAD replaces the installed one and remains when the mod is reinstalled or removed.

## Releases

CI packs the mod on pushes to `main` and on pull requests. A `v` tag matching `mod.json` publishes an attested `tinkerglass-mod.zip`. Proxy announcements use the reusable workflow's default configuration. A failed announcement produces a workflow warning; the published release remains available. The build and release jobs in `ci.yml` pin the same marketplace platform revision; update both pins together when upgrading the SDK. The repository must have the `tinkerglass-mod` topic for announcements to be accepted.

## License

The [original mod](https://github.com/MaxDeavy/tinkerglass-doom) is by MaxDeavy. The engine under `engine/` is [doomgeneric](https://github.com/ozkl/doomgeneric), a port of Chocolate Doom. Its files are GPL-2.0-or-later, and the license text is in `LICENSE.doomgeneric`. The program is linked with tinkerglass's `tg_ui`, which is AGPL-3.0-or-later, so the combined program follows AGPL-3.0 section 13. The engine itself stays GPL-2.0-or-later. `doom1.wad` is id Software's shareware and is not under either license.

Three engine files are changed for the goggles. `g_game.c` adds continuous yaw to the direction the player faces. `r_main.c` shifts the horizon with pitch. `d_main.c` recognizes a Doom II game in a file named `doom1.wad`.
