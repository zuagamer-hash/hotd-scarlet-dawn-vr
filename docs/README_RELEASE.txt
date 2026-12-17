HOUSE OF THE DEAD: SCARLET DAWN VR
==================================
Point the controller and shoot, like a real light gun, in VR.
Runs the arcade version of the game through praydog's UEVR, with a
light-gun plugin made for it.

YOU NEED
  * A PC VR headset that works with SteamVR (Steam Frame, Quest via Link or
    Steam Link or Virtual Desktop, Index, Vive, Rift...)
  * Steam with SteamVR installed
  * Your own copy of the game folder: the arcade PC version that has the
    folders AMDaemon and Hodzero inside (JConfig build). It is not included.

INSTALL (one time, about a minute)
  1. Unzip this folder anywhere you like (for example C:\Games).
  2. Drag your game folder onto "Install HOTD VR.exe".
     (Or double-click the installer and drop the folder on its window, or
      put the game folder inside the Game folder here first.)
  3. Press INSTALL if it has not started by itself. Done.

  The installer finds the game even if you drop a folder above it, sets the
  game's input settings, installs the VR files and adds
  "House of the Dead: Scarlet Dawn VR" to your Steam library (under VR) and
  to your desktop. If Steam is open it asks to restart Steam once.
  If .NET 6 Desktop Runtime is missing (UEVR needs it), it offers the
  download from Microsoft: run that file once.

PLAY
  Start "House of the Dead: Scarlet Dawn VR" from Steam or the desktop and
  put the headset on. SteamVR and the game start by themselves; VR kicks in
  about 15 seconds after the game window appears.

CONTROLS (right hand = gun)
  Right trigger ................ shoot
  Point away from the screen
    and shoot .................. reload (like the arcade)
  Right grip / A ............... reload
  Right B ...................... special weapon
  Left grip .................... graphics: low / medium / high
                                 (the name pops up in front of you)
  START ........................ Steam Frame: MENU or VIEW
                                 Quest / Rift: left MENU or X
                                 Index: left A        Vive: left MENU
  Left stick click ............. insert coin
  Right stick click ............ select (switch gun)
  Thumbsticks .................. up / down / left / right in menus
  In menus the laser moves the cursor; the trigger picks.

GRAPHICS
  low     70% resolution, fastest (default)
  medium  85% resolution, lamp shadows, more effects
  high    full resolution, everything on, most detail
  Your choice is kept for next time.

IF SOMETHING GOES WRONG
  * Nothing happens / "game not found": run the installer again and drop
    the folder that has AMDaemon and Hodzero inside.
  * The game crashes right when VR starts: open launcher.ini here and raise
    inject_delay=15 to 25.
  * The game keeps crashing on start: turn off the Steam Overlay for this
    game (Steam > right-click the game > Properties > General).
  * Logs: launcher.log and setup.log here, and the UEVR log in
    %APPDATA%\UnrealVRMod\Hodzero-Win64-Shipping\log.txt
  * All gun / graphics settings: hotd_gun.ini in
    %APPDATA%\UnrealVRMod\Hodzero-Win64-Shipping\plugins (changes apply live)

UNINSTALL
  Delete this folder and %APPDATA%\UnrealVRMod\Hodzero-Win64-Shipping, and
  remove the game from your Steam library. The game's own input settings
  were kept as AMDaemon\*.before_vr (rename them back to undo).

CREDITS
  UEVR by praydog (MIT license). See the licenses folder.
