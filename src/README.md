# BobLimt

Native Windows C++ (Win32 + Direct2D) network limiter for Destiny 2.

Version 5.0 is a cleanup release: no accounts, no online backend, no updater,
and a new single-window UI.

## Build

Needs Visual Studio 2022 (or Build Tools) with the **Desktop development with C++** workload.

Quickest way, from the repo folder:

```bat
build.bat Release
```

Output: `bin\standalone\Release\BobLimt.exe`. `build.bat` also copies everything
the app needs next to it (WinDivert files, `qbtxr54.xaml`, the font,
`steamfix.bat`, the guide, an `Ahk` folder, and your `BobLimt.cfg` and
`tuning.ini` from `runtime\`), so that folder is ready to run. The cfg and
`tuning.ini` are only copied when the output folder doesn't have them yet, so
rebuilding keeps your current settings.

Or open `BobLimt.sln` in Visual Studio and build `Release | x64`
(output: `bin\x64\Release\BobLimt.exe`), or use `.\build.ps1 -Configuration Release`.

## Runtime files

Run BobLimt from one folder containing:

```text
BobLimt.exe
BobLimt.cfg          (created on first run; packaging\BobLimt.default.cfg is a starter)
WinDivert.dll
WinDivert64.sys
qbtxr54.xaml
MapleMono-Bold.ttf
```

BobLimt needs administrator rights because WinDivert captures packets.
The cfg, `tuning.ini`, logs and run records are always kept next to the exe,
whatever folder it is started from.

Packets are picked by port (3074, 27015-27205, 7500-7509, 30000-30009). Every
packet on those ports goes to the modules, whichever program sent it. (5.0.94
passed other programs' connections straight through using a flow tracker; that
broke Reconnect, so the tracker is off since 5.0.103.)
Fonts placed in an `assets\` folder next to the exe are picked up
automatically (the UI prefers Inter if it is installed, else Segoe UI).

## What's in the app

The main window is compact (880x600) with a slim top bar: the page name on the
left, one icon per page in the middle (hover an icon for its name), and the
overlay on/off, Launch Destiny 2, minimize and close buttons on the right.

- **Dashboard**: the "Limiter on" tick box (with the ticked modules shown as
  small pills), shortcut icons to every page, and a Destiny 2 panel with the clears
  calendar (three months, hover a day for its raids and dungeons), today's
  clears, your current activity and fireteam.
- **Modules**: per-module options (buffering, auto resync, 30k slow, Load
  Manipulation duration, and so on).
- **Binds**: keyboard binds and controller binds for every module and timer.
- **Settings**: Bungie ID, timers, background binds, controller binds, packet log.
- **Swaps**: loadout swap profiles.
- **Overlay**: overlay blocks, badges, accent color, region editor.
- **Crosshair**: crosshair overlay.
- **Scripts**: AHK script manager (`Ahk\` folder next to the exe).

The `_` button sends BobLimt to the tray. The overlay only shows while
Destiny 2 is the foreground window. While the limiter is off, every port and
Game Pause are locked; switching it off also resumes a paused game. Game Pause
resumes only the threads it paused, and if BobLimt crashes while the game is
paused, the FPS Cap watchdog resumes it.

### Modules

3074 (DL / UL / DL Slow / UL Slow), Reinject, 27k (DL / UL), 7500 API block and
reset, 30k, 30k Slow, Super 30k, Reconnect, Load Manipulation, the swap
triggers (Shot Sync, Drip Flush) and Game Pause. The first-input timer
(Arm / Pause / Reset) and the crosshair toggle can be bound too.

### Controller binds

Settings → **Controller binds** (or the switch at the top of the Binds page).

- Xbox controllers are read through XInput. PlayStation controllers
  (DualShock 4, DualSense, DualSense Edge; USB or Bluetooth) are read straight
  from their HID reports, so they work without Steam Input or DS4Windows.
- On the Binds page click a bind in the **Controller** column, then hold the
  button or combo (e.g. `LB + D-Pad Up`) and let go. Esc or right-click clears it.
- When two combos share buttons, the one with more buttons wins
  (`LB + A` fires instead of `A`).
- The game still receives the buttons you press, so pick combos you don't use in game.
- Respects **Background binds** in Settings: by default binds only fire
  while Destiny 2 is focused.

### Bungie ID

Only used for the public Bungie API: today's raid/dungeon clears, current
activity and fireteam, and the run timer. Enter it as `Name#1234` in Settings.
No login, OAuth or client secret.

### Packet log

Settings → **Packet log**. When on, blocked packets are written locally to
`PacketLogs\packets-YYYY-MM-DD.csv` next to the exe (one file per day,
written on a background thread). Nothing is uploaded. **Log files → Open folder**
opens it.

## Tuning

`tuning.ini` (created next to the exe on first run, re-read every second)
holds the resync and hold timings: 3074 untick backlog slice, resync stall
and filter windows, an experimental handshake kick, the 30k Slow hold time
and flush-on-untick, and `timing_log=1` for `BobLimt.timing.log`. Defaults reproduce the original
behaviour. See `packaging\README.txt` for each value.

## Settings file

Settings are kept in `BobLimt.cfg`. Older config files still load: keys for
removed features are ignored, and everything else (keybinds, swaps, overlay
layout, timers, Bungie ID) carries over.

## Removed in 5.0

- Accounts, sign-in, hardware/IP lock, cloud config sync, anti-cheat audit
  upload, and the whole Supabase backend
- Weekly and all-time leaderboards, blocked-traffic totals
- Limiter sessions (host/join, session pulses and their binds)
- 3074 Alt and 27k Alt modules
- 7500 Release Shot, RON 30k, Auto Join
- Auto updater
- Tick sound, custom badge icons, window background image
- Discord button, module tiles and run timer on the dashboard (the run timer
  still runs and shows on the overlay)
