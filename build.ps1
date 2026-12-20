#Requires -Version 5.1
<#
    SnapCapture build & test script.
    Compiles modular C++17 sources under src/ into a single statically linked Windows executable,
    and optionally builds and runs the native unit test suite under tests/.
#>

[CmdletBinding()]
param(
    [string]$OutputName = 'CaptureTool.exe',

    [ValidateSet('x64', 'x86')]
    [string]$Architecture = 'x64',

    [switch]$Strip,

    [switch]$Test,

    [switch]$Run
)

$ErrorActionPreference = 'Stop'

function Write-Step { param([string]$Message) Write-Host "[build] $Message" -ForegroundColor Cyan }
function Write-Ok    { param([string]$Message) Write-Host "[ ok  ] $Message" -ForegroundColor Green }
function Write-Err   { param([string]$Message) Write-Host "[fail ] $Message" -ForegroundColor Red }

Write-Host ''
Write-Host '==========================================' -ForegroundColor Cyan
Write-Host '  SnapCapture Build Script (C++17)' -ForegroundColor Cyan
Write-Host '==========================================' -ForegroundColor Cyan
Write-Host ''

$gxx = Get-Command g++ -ErrorAction SilentlyContinue
if (-not $gxx) {
    Write-Err 'g++.exe was not found in PATH.'
    Write-Host '       Install MinGW-w64 (GCC 11+) and make sure its bin directory is on PATH.' -ForegroundColor Yellow
    exit 1
}

Write-Step ("Compiler : {0}" -f $gxx.Source)
Write-Step ("Version  : {0}" -f $(& g++ --version | Select-Object -First 1))
Write-Step ("Target   : {0}" -f $Architecture)

$projectRoot = $PSScriptRoot
Push-Location $projectRoot

try {
    $appSources = @(
        'src/main.cpp',
        'src/core/json_lite.cpp',
        'src/core/config.cpp',
        'src/core/dpi.cpp',
        'src/annotation/shapes.cpp',
        'src/annotation/mosaic.cpp',
        'src/annotation/renderer.cpp',
        'src/capture/screen_capture.cpp',
        'src/capture/clipboard_io.cpp',
        'src/capture/scroll_stitcher.cpp',
        'src/capture/scroll_capture.cpp',
        'src/system/hotkey.cpp',
        'src/system/tray.cpp',
        'src/ui/toolbar_layout.cpp',
        'src/ui/pin_window.cpp',
        'src/ui/settings_window.cpp',
        'src/ui/overlay_window.cpp'
    )

    foreach ($src in $appSources) {
        if (-not (Test-Path -LiteralPath $src)) {
            Write-Err "Missing source file: $src"
            exit 1
        }
    }

    $commonFlags = @('-std=c++17', '-O3', '-Wall', '-Wextra', '-Werror', '-Isrc', '-static')
    if ($Architecture -eq 'x86') { $commonFlags += '-m32' }

    $libs = @(
        '-lgdi32', '-lgdiplus', '-lshlwapi', '-luser32',
        '-lshell32', '-lole32', '-lcomdlg32', '-ldwmapi', '-limm32'
    )

    if ($Test) {
        $testBin = 'SnapCaptureTests.exe'
        $testSources = @(
            'tests/test_suite.cpp',
            'src/core/json_lite.cpp',
            'src/core/config.cpp',
            'src/core/dpi.cpp',
            'src/annotation/shapes.cpp',
            'src/annotation/mosaic.cpp',
            'src/capture/scroll_stitcher.cpp',
            'src/system/hotkey.cpp',
            'src/ui/toolbar_layout.cpp'
        )
        $testArgs = $commonFlags + $testSources + @('-o', $testBin) + $libs
        Write-Step "Compiling unit tests ($testBin) ..."
        & g++ @testArgs
        if ($LASTEXITCODE -ne 0) {
            Write-Err "Unit test compilation failed with exit code $LASTEXITCODE."
            exit $LASTEXITCODE
        }
        Write-Step "Running unit tests ..."
        & ".\$testBin"
        $testCode = $LASTEXITCODE
        Remove-Item -LiteralPath $testBin -ErrorAction SilentlyContinue
        if ($testCode -ne 0) {
            Write-Err "Unit tests failed with exit code $testCode."
            exit $testCode
        }
        Write-Ok 'All unit tests passed.'
    }

    $compileArgs = $commonFlags + @('-mwindows')
    if ($Strip) { $compileArgs += '-s' }
    $compileArgs += $appSources
    $compileArgs += @('-o', $OutputName)
    $compileArgs += $libs

    Write-Step "Compiling $OutputName ..."
    & g++ @compileArgs

    if ($LASTEXITCODE -ne 0) {
        Write-Err "Compilation failed with exit code $LASTEXITCODE."
        exit $LASTEXITCODE
    }

    $exe = Get-Item -LiteralPath $OutputName
    Write-Ok ("Build succeeded: {0} ({1:N2} MB)" -f $exe.Name, ($exe.Length / 1MB))
    Write-Step ("Output: {0}" -f $exe.FullName)

    if ($Run) {
        Write-Step 'Launching executable...'
        Start-Process -FilePath $exe.FullName
    }
}
finally {
    Pop-Location
}
