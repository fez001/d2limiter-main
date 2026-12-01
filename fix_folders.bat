@echo off
cd /d "%~dp0src"

:: Create the missing folders
for %%d in (ui core run system config bungie modules interception backend input log app) do (
    if not exist "%%d" mkdir "%%d"
)

:: Move files to their correct folders
move Binds.* ui\ >nul 2>&1
move Crosshair.* ui\ >nul 2>&1
move DestinyIcons.h ui\ >nul 2>&1
move Dx.* ui\ >nul 2>&1
move KeyDisplay.* ui\ >nul 2>&1
move MainScreen.* ui\ >nul 2>&1
move OverlayUi.* ui\ >nul 2>&1
move OverlayPaint.cpp ui\ >nul 2>&1
move Screens.* ui\ >nul 2>&1
move SettingsList.* ui\ >nul 2>&1
move Theme.* ui\ >nul 2>&1
move Widgets.* ui\ >nul 2>&1

move Packet.* core\ >nul 2>&1
move PacketProvider.* core\ >nul 2>&1
move TcpReordering.* core\ >nul 2>&1
move Tuning.* core\ >nul 2>&1
move Types.h core\ >nul 2>&1

move FirstInputTimer.* run\ >nul 2>&1
move RunTimer.* run\ >nul 2>&1
move SwapFrameTiming.* run\ >nul 2>&1

move FrameLimiter.* system\ >nul 2>&1
move Win32Automation.* system\ >nul 2>&1
move AtomicFile.h system\ >nul 2>&1

move Config.* config\ >nul 2>&1
move ConfigBlob.* config\ >nul 2>&1

move ClearTracker.* bungie\ >nul 2>&1
move Presence.* bungie\ >nul 2>&1
move BungieHttp.h bungie\ >nul 2>&1

move Modules.* modules\ >nul 2>&1
move InterceptionManager.* interception\ >nul 2>&1
move WinDivertBackend.* backend\ >nul 2>&1
move ControllerInput.* input\ >nul 2>&1
move HotkeyService.* input\ >nul 2>&1
move PacketLog.* log\ >nul 2>&1
move Version.h app\ >nul 2>&1

echo Folders organized successfully!
pause