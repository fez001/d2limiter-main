@echo off
setlocal enabledelayedexpansion

cd /d "%~dp0"

:: Strip the trailing backslash so quotes don't break the compiler
set "ROOT=%~dp0"
if "%ROOT:~-1%"=="\" set "ROOT=%ROOT:~0,-1%"

set "CONFIG=%~1"
if "%CONFIG%"=="" set "CONFIG=Release"

if /I not "%CONFIG%"=="Debug" if /I not "%CONFIG%"=="Release" (
    echo Usage: build.bat [Debug^|Release]
    exit /b 1
)

set "VCVARS="
if defined VSINSTALLDIR if exist "%VSINSTALLDIR%\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%VSINSTALLDIR%\VC\Auxiliary\Build\vcvars64.bat"

if not defined VCVARS (
    for %%r in ("%ProgramFiles%\Microsoft Visual Studio" "%ProgramFiles(x86)%\Microsoft Visual Studio") do (
        if exist "%%~r" (
            for /f "delims=" %%i in ('dir /b /s /o-n "%%~r\vcvars64.bat" 2^>nul') do (
                if not defined VCVARS set "VCVARS=%%i"
            )
        )
    )
)

if not defined VCVARS (
    echo vcvars64.bat was not found. Please install Visual Studio or Build Tools with C++.
    exit /b 1
)

call "%VCVARS%" x64 >nul 2>nul
if errorlevel 1 exit /b 1

set "OUTDIR=%ROOT%\bin\standalone\%CONFIG%"
set "OBJDIR=%ROOT%\obj\standalone\%CONFIG%"
if not exist "%OUTDIR%" mkdir "%OUTDIR%"
if not exist "%OBJDIR%" mkdir "%OBJDIR%"

set "SOURCES="
for /r "%ROOT%\src" %%f in (*.cpp) do (
    set SOURCES=!SOURCES! "%%f"
)

:: Compile the resource file safely (tells it to look in the root and src folders)
rc /nologo /i "%ROOT%" /i "%ROOT%\src" /fo"%OBJDIR%\BobLimt.res" "%ROOT%\BobLimt.rc"
if errorlevel 1 exit /b 1

set "MODE=/O2 /MT /DNDEBUG"
if /I "%CONFIG%"=="Debug" set "MODE=/Zi /Od /MDd"

:: Compile C++ files
cl /nologo /EHsc /std:c++20 /W4 /permissive- /utf-8 /sdl %MODE% ^
  /DWIN32 /D_WINDOWS /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS /DUNICODE /D_UNICODE ^
  /I"%ROOT%\src" /I"%ROOT%" /Fo"%OBJDIR%\\" !SOURCES! ^
  "%OBJDIR%\BobLimt.res" ^
  /link /OUT:"%OUTDIR%\BobLimt.exe" User32.lib Gdi32.lib Advapi32.lib Crypt32.lib ^
  Comdlg32.lib Gdiplus.lib Ole32.lib Shell32.lib Winhttp.lib Winmm.lib Windowscodecs.lib Ws2_32.lib ^
  /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup /MANIFEST:EMBED /MANIFESTUAC:"level='requireAdministrator' uiAccess='false'"

if errorlevel 1 exit /b 1

:: Copy runtime files if they exist in the expected folders
for %%f in ("%ROOT%\assets\qbtxr54.xaml" "%ROOT%\assets\MapleMono-Bold.ttf" "%ROOT%\runtime\WinDivert.dll" "%ROOT%\runtime\WinDivert64.sys" "%ROOT%\packaging\steamfix.bat" "%ROOT%\packaging\README.txt") do (
    if exist "%%~f" copy /Y "%%~f" "%OUTDIR%\" >nul
)
if not exist "%OUTDIR%\Ahk" xcopy /E /I /Q /Y "%ROOT%\runtime\Ahk" "%OUTDIR%\Ahk" >nul
if not exist "%OUTDIR%\tuning.ini" (
    if exist "%ROOT%\runtime\tuning.ini" copy /Y "%ROOT%\runtime\tuning.ini" "%OUTDIR%\" >nul
)
if not exist "%OUTDIR%\BobLimt.cfg" (
    if exist "%ROOT%\runtime\BobLimt.cfg" (
        copy /Y "%ROOT%\runtime\BobLimt.cfg" "%OUTDIR%\" >nul
    ) else if exist "%ROOT%\packaging\BobLimt.default.cfg" (
        copy /Y "%ROOT%\packaging\BobLimt.default.cfg" "%OUTDIR%\BobLimt.cfg" >nul
    )
)

echo.
echo Built "%OUTDIR%\BobLimt.exe"
echo Ready to run from "%OUTDIR%"
pause