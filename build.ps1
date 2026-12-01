<#
.SYNOPSIS
    Builds BobLimt with Visual Studio 2022.
.PARAMETER Configuration
    Release or Debug (default: Release).
.PARAMETER Method
    MSBuild (builds BobLimt.sln with v143 toolset) or CLI (builds via vcvars64 and cl.exe).
#>
[CmdletBinding()]
param(
    [ValidateSet('Release', 'Debug')]
    [string]$Configuration = 'Release',

    [ValidateSet('MSBuild', 'CLI')]
    [string]$Method = 'MSBuild'
)

$ErrorActionPreference = 'Stop'
$ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path

# Locate VS2022 using vswhere
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) {
    $vswhere = "${env:ProgramFiles}\Microsoft Visual Studio\Installer\vswhere.exe"
}
if (-not (Test-Path $vswhere)) {
    throw "vswhere.exe not found. Ensure Visual Studio 2022 is installed."
}

$vsPath = & $vswhere -version '[17.0,18.0)' -latest -products * -property installationPath
if (-not $vsPath) {
    throw "Visual Studio 2022 (version 17.x) was not detected by vswhere."
}

Write-Host "Found Visual Studio 2022 at: $vsPath" -ForegroundColor Cyan

if ($Method -eq 'MSBuild') {
    # Locate MSBuild inside VS2022 installation
    $msbuild = & $vswhere -version '[17.0,18.0)' -latest -requires Microsoft.Component.MSBuild -find 'MSBuild\**\Bin\MSBuild.exe' | Select-Object -First 1
    if (-not $msbuild -or -not (Test-Path $msbuild)) {
        throw "MSBuild.exe was not found in VS2022 installation."
    }

    $slnPath = Join-Path $ScriptDir "BobLimt.sln"
    if (-not (Test-Path $slnPath)) {
        $slnPath = Join-Path $ScriptDir "BobLimt.vcxproj"
    }

    Write-Host "Compiling with MSBuild ($Configuration | x64 | PlatformToolset=v143)..." -ForegroundColor Green
    & $msbuild $slnPath `
        "/p:Configuration=$Configuration" `
        "/p:Platform=x64" `
        "/p:PlatformToolset=v143" `
        "/m" `
        "/v:minimal"

    if ($LASTEXITCODE -ne 0) {
        throw "MSBuild failed with exit code $LASTEXITCODE."
    }

    $outDir = Join-Path $ScriptDir "bin\x64\$Configuration"
}
else {
    # Standalone CLI mode
    $vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
    if (-not (Test-Path $vcvars)) {
        throw "vcvars64.bat not found at $vcvars."
    }

    $outDir = Join-Path $ScriptDir "bin\standalone\$Configuration"
    $objDir = Join-Path $ScriptDir "obj\standalone\$Configuration"
    New-Item -ItemType Directory -Force -Path $outDir, $objDir | Out-Null

    $sources = (Get-ChildItem -Path (Join-Path $ScriptDir "src") -Filter "*.cpp" -Recurse | ForEach-Object { "`"$($_.FullName)`"" }) -join ' '
    $rcFile = Join-Path $ScriptDir "BobLimt.rc"
    $resFile = Join-Path $objDir "BobLimt.res"

    $cmd = @"
call "$vcvars" x64 >nul
rc /nologo /fo"$resFile" "$rcFile"
if errorlevel 1 exit /b 1
cl /nologo /EHsc /std:c++20 /W4 /permissive- /utf-8 /sdl $(if ($Configuration -eq 'Debug') { '/Zi /Od /MDd' } else { '/O2 /MT /DNDEBUG' }) ^
  /DWIN32 /D_WINDOWS /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS /DUNICODE /D_UNICODE ^
  /I"$ScriptDir\src" /Fo"$objDir\\" $sources "$resFile" ^
  /link /OUT:"$outDir\BobLimt.exe" User32.lib Gdi32.lib Advapi32.lib Crypt32.lib ^
  Comdlg32.lib Gdiplus.lib Ole32.lib Shell32.lib Winhttp.lib Winmm.lib Windowscodecs.lib Ws2_32.lib ^
  /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup /MANIFEST:EMBED /MANIFESTUAC:"level='requireAdministrator' uiAccess='false'"
"@

    Write-Host "Compiling with MSVC CLI ($Configuration)..." -ForegroundColor Green
    $tempBat = [System.IO.Path]::GetTempFileName() + ".bat"
    Set-Content -Path $tempBat -Value $cmd
    & cmd.exe /c $tempBat
    $compileExit = $LASTEXITCODE
    Remove-Item -Force $tempBat
    if ($compileExit -ne 0) {
        throw "CLI compile failed with exit code $compileExit."
    }
}

# Stage runtime files next to executable
$runtimeFiles = @(
    "assets\qbtxr54.xaml",
    "assets\MapleMono-Bold.ttf",
    "runtime\WinDivert.dll",
    "runtime\WinDivert64.sys",
    "packaging\steamfix.bat",
    "packaging\README.txt"
)

foreach ($f in $runtimeFiles) {
    $srcPath = Join-Path $ScriptDir $f
    if (Test-Path $srcPath) {
        Copy-Item -Path $srcPath -Destination $outDir -Force
    }
}

$ahkSrc = Join-Path $ScriptDir "runtime\Ahk"
$ahkDst = Join-Path $outDir "Ahk"
if ((Test-Path $ahkSrc) -and -not (Test-Path $ahkDst)) {
    Copy-Item -Path $ahkSrc -Destination $ahkDst -Recurse -Force
}

$tuningSrc = Join-Path $ScriptDir "runtime\tuning.ini"
$tuningDst = Join-Path $outDir "tuning.ini"
if ((Test-Path $tuningSrc) -and -not (Test-Path $tuningDst)) {
    Copy-Item -Path $tuningSrc -Destination $tuningDst -Force
}

$cfgDst = Join-Path $outDir "BobLimt.cfg"
if (-not (Test-Path $cfgDst)) {
    $cfgSrc = Join-Path $ScriptDir "runtime\BobLimt.cfg"
    $cfgDefault = Join-Path $ScriptDir "packaging\BobLimt.default.cfg"
    if (Test-Path $cfgSrc) {
        Copy-Item -Path $cfgSrc -Destination $cfgDst -Force
    } elseif (Test-Path $cfgDefault) {
        Copy-Item -Path $cfgDefault -Destination $cfgDst -Force
    }
}

Write-Host "`nBuild complete: $(Join-Path $outDir 'BobLimt.exe')" -ForegroundColor Green
Write-Host "Binaries and runtime dependencies ready in: $outDir" -ForegroundColor Green
