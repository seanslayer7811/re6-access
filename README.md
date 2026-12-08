# RE6 Access 0.51

Speaks Resident Evil 6 through NVDA, or the Windows voice when NVDA is not running: menu text, screen text, quick time events (QTEs) and interaction prompts. Plays a sound while an item lies near the player and a sound on each pickup. Nothing else: the game's input and settings are left alone.

## 0.51: speech and item sounds only
By request, 0.51 is cut back to the mod's first two jobs. Everything else from 0.3 to 0.50 was removed from the source (the full 0.48 source is kept in `archive\0.48-source`, and the 0.50 Lite build, which switched the same features off with a compile-time flag but kept the aim lock and the F1 menu, in `archive\0.50-lite-source`). Gone: the objective guide and L1, routes, beacons and the nav mesh, story rules, stage steps and landmarks, hazards and the gas chase, saved spots (F6, F11), auto walk (F2, F4, Numpad 2, LB + A), teleport (F3), the camera turn, the guide beacon (F7), repeat (F8), Auto QTE (F9), the Steam menu (F10), infinite health (Numpad 1), health and ammo (A while aiming), the aim lock, the F1 settings menu, F12 marks, the markers the mod added to the HUD, the XInput hook and the Steam callback hooks. The eight sounds those features used are in `archive\unused-sounds`.

What stays:
- **Speech of everything the game draws as text** through the four text hooks, with the button legends and bare numbers skipped and blinking text read once.
- **Picture menus** (title, campaign, character and chapter select, options, the item screens): the cursor is learned per screen and each entry is read, with "2 of 5", "locked" and the options screens' "choice 3 of 5".
- **QTEs and prompts** as they go live: "Press A", "Mash A", "Press LB and RB together", "Door, Press A", "Partner action. Press A", "Ledge, Press A to climb up or drop down", and the spinning ring with a tone at each target. Button names follow the controller plugged in.
- **Item sounds:** Item Nearby (two files, the close one under 5 m) panned toward the nearest item within 30 m, and Pick Up or Ammo Pick Up on a pickup. Item names are still learned from the pickup line and saved under `[ItemNames]`, which is how ammo is told apart.
- Settings in `re6access.ini` only: `Enabled`, `ItemBeep`, `ButtonNames`, `[Sounds]` volumes, `[Speech] Speed` and `Subtitles`, `[QTE]` names, `[MenuCursor]`, `[MenuNames]`.

No key does anything in this build. Input is read (keyboard and controllers 1 to 4) only to time speech and to tell the picture menus when a direction was pressed.

## How it works
- `dinput8.dll` in the game folder is a proxy that the game loads on its own. It passes DirectInput through unchanged.
- It hooks the four game functions that put text on GUI text objects (`cGUIInstMessage`/`cGUIInstText` setMessage, 0x011B19B0, 0x011B1A30, 0x011B2AD0, 0x011B2BA0). Before patching any hook, it checks the bytes at that address and skips that feature on any other game build.
- The game redraws menu text every frame, so the mod tracks which texts are on screen. A text speaks when it appears. Button legends and bare numbers are skipped. A text that reappears without navigation speaks at most once per 10 seconds, which stops loops.
- `sActionButton::request` (004E7DA0) is hooked to see every prompt and QTE unit; each is spoken the moment the game marks it live (byte +5). The button comes from the game's own mask table (0150F430) and icon table (0150F4CC), so "Mash" and "together" are said where the sighted player sees those icons. A prompt that goes live on a loop three times in 20 s is muted until it stops for 30 s.
- The objective HUD builder (0099F3F0) is hooked only to find the `uIdGoal` unit, which holds the player (+20Ch) and the viewport (+68h). The mod reads the player's position and the camera's view matrix from it, for the item sounds. It writes nothing there.
- Items are `uItem` units (DTI 017DC670, guns under uWeapon 017F9960 left out) in the unit manager's lines at [018645F4], standing at +0F0h; they're scanned five times a second. An item within 3 m that vanishes while a pickup prompt was up is a pickup.
- Every screen is a uId GUI unit. `src/menu_table.inc` lists 102 of them with their vtables; each class's per-frame move slot is wrapped with a stub that records which screens are open, and the cursor offset is learned from single direction presses (see the comment above `UpdateMenus`). Learned offsets are saved under `[MenuCursor]`.
- The mod sends nothing over the network.

## Logging
The log is `%LOCALAPPDATA%\RE6 Access\re6access.log`. One log per game start; the last two sessions are kept as `re6access-previous.log` and `re6access-previous2.log`. Lines: `SPOKEN` (every utterance), `SHOW` (every text as it appeared, with its caller), `INPUT`, `QTE` (every prompt unit, with its code, mask, icon and owner class), `MENU`, `ITEM`, `SOUND`, and `CRASH` with the code, module, registers and the mod's return addresses if the game crashes.

## Build
`build.cmd` builds the 32-bit DLL with MSVC 2022 and runs `build\replay-test.exe`. The tests cover text cleanup, the angle to an item, the options screens, item name learning and the pickup sound, button names, picture menu learning, WAV decoding and the sound pack, and subtitles. Give the test a log path to replay it, for example `analysis\log-0.1.txt`.

`build-installer.cmd` builds the mod, then `RE6 Access Setup.exe` from `installer\` with the DLL, the NVDA client, the four sounds, the guide and a default `re6access.ini` as resources, and puts Setup, `Install instructions.txt`, `RE6 Access guide.html` and a zip of the three in `dist\`. Setup is unchanged from 0.35: accessible task dialogs, finds the game through Steam, backs up another mod's `dinput8.dll`, registers for uninstall under HKCU. Command line: `/install ["folder"] [/quiet]`, `/uninstall ["folder"] [/quiet] [/keepsettings | /removesettings]`.

`install.ps1` installs from the source tree (and `-Uninstall` removes), for development.

## Turn off or remove
- Turn off: set `Enabled=0` in `re6access.ini` in the game folder.
- Remove: Setup, or `powershell -ExecutionPolicy Bypass -File install.ps1 -Uninstall`.

## Known gaps
- Picture menus say "Item N" until their entries are named in `[MenuNames]`; campaign, character and chapter select are named built in.
- In split-screen, the partner's screen text is also spoken.
- An item's name is learned from the first text line after its pickup; a HUD line shown at the same moment can be taken for it, which only affects which pickup sound plays. Wrong names can be removed from `[ItemNames]`.
