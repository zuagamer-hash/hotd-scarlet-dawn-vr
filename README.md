# House of the Dead: Scarlet Dawn VR

Point-and-shoot light-gun play for the arcade PC version of *House of the Dead: Scarlet Dawn* in VR.
It runs the game through [praydog's UEVR](https://github.com/praydog/UEVR) and adds a native UEVR plugin built for this game.

**No game files are included.** You need your own copy of the game.

## Features

- Aim with the controller like a real light gun. The laser, the shots and the menu cursor all follow it, and you can shoot anywhere in 3D, not only at the screen area.
- The game's own gun model sits in your hand. You get haptic kick on every shot and a 3D muzzle flash where each shot lands.
- Arcade-style reloads: point away and shoot, or use the grip.
- Three graphics presets (low, medium, high), switched with the left grip. An in-headset popup shows which one is active.
- Bindings for Steam Frame, Quest/Rift Touch, Index and Vive controllers.
- One-click start from Steam. SteamVR, the game and UEVR all start by themselves, and the UEVR window stays hidden.
- A drag-and-drop installer that adds a Steam library entry (as a VR game) and a desktop shortcut.

## For players

1. Download the release zip and unzip it anywhere.
2. Drag your game folder (the one with `AMDaemon` and `Hodzero` inside) onto **`Install HOTD VR.exe`**.
3. Start **House of the Dead: Scarlet Dawn VR** from Steam or the desktop, then put the headset on.

You need SteamVR and the Microsoft .NET 6 Desktop Runtime. UEVR's injector needs .NET 6, and the installer offers to download it if it's missing.
The full player guide is in [`docs/README_RELEASE.txt`](docs/README_RELEASE.txt).

## Building

You need Visual Studio 2019 or 2022, or the Build Tools, with the C++ workload.

```bat
build.bat        :: out\hotd_gun.dll, out\HOTD Scarlet Dawn VR.exe, out\Install HOTD VR.exe
package.bat      :: dist\HOTD Scarlet Dawn VR\ and dist\HOTD_Scarlet_Dawn_VR.zip
```

`package.bat` needs the UEVR binaries in `third_party\UEVR\` first. See [`third_party/README.md`](third_party/README.md).

## Layout

| Path | What |
|---|---|
| `src/hotd_gun.cpp` | The UEVR plugin: aim, buttons, gun model, flash, graphics presets, popup |
| `src/launcher.cpp` | `HOTD Scarlet Dawn VR.exe`: starts SteamVR and the game (without the Steam overlay), then injects UEVR |
| `src/setup.cpp` | `Install HOTD VR.exe`: the drag-and-drop installer, including the Steam `shortcuts.vdf` writer |
| `src/common.h` | Shared by the installer and launcher: game detection, profile install, JConfig settings |
| `src/frame_binding.h`, `src/other_bindings.h` | Controller bindings the plugin writes. `tools/genbind.pl` generates the second |
| `profile/` | UEVR profile for `Hodzero-Win64-Shipping`: UEVR settings, action manifest, bindings, default `hotd_gun.ini` |
| `jconfig/` | JConfig key and mouse settings the plugin expects (keys 1/2/3/Z/X/C/V/arrows, Windows API mouse) |
| `include/` | UEVR plugin API and OpenVR headers |
| `docs/NOTES.txt` | Technical notes: how the aiming, menus, focus and flash work |

## Credits

- UEVR by praydog (MIT).
- OpenVR by Valve (BSD-3-Clause).
- OpenXR loader by Khronos (Apache-2.0).

See [`third_party/LICENSES.txt`](third_party/LICENSES.txt). This project's own code is under the MIT license ([`LICENSE`](LICENSE)).
