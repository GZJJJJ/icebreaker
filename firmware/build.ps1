param(
    [switch]$Flash,
    [string]$Port = "COM4"
)

$ErrorActionPreference = "Stop"
# Use the currently activated ESP-IDF installation and the project's saved menuconfig.
if ($env:IDF_PATH -and $env:IDF_PYTHON_ENV_PATH) {
    $idf = Join-Path $env:IDF_PATH 'tools\idf.py'
    $interpreter = Join-Path $env:IDF_PYTHON_ENV_PATH 'Scripts\python.exe'
    Push-Location -LiteralPath $PSScriptRoot
    try {
        & $interpreter $idf -D IDF_TARGET=esp32s3 -D ICEBREAKER_TEXT_UI_TEST=OFF build
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        if ($Flash) {
            $portArgs = if ($PSBoundParameters.ContainsKey('Port')) { @('-p', $Port) } else { @() }
            & $interpreter $idf @portArgs flash monitor
            if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        }
    } finally { Pop-Location }
    return
}
# Compatibility with the original lab PC's offline toolchain and Wi-Fi files.
$idfPath = "C:\Users\Joe\esp\v5.5.6\esp-idf"
$idfProfile = "C:\Espressif\tools\Microsoft.v5.5.6.PowerShell_profile.ps1"

if (-not (Test-Path $idfPath) -or -not (Test-Path $idfProfile)) {
    throw "Open an activated ESP-IDF 5.5.6 PowerShell, then rerun this command."
}

. $idfProfile
$env:PYTHONUTF8 = "1"
$env:IDF_TOOLCHAIN = "clang"

# The offline tool bundle ships a target-prefixed assembler, while this
# Windows GCC driver asks PATH for the generic name "as". Keep the workaround
# local to this project instead of modifying the system/MSYS installation.
$xtensaBin = "C:\Espressif\tools\xtensa-esp-elf\esp-14.2.0_20260121\xtensa-esp-elf\bin"
$shimDir = Join-Path $PSScriptRoot ".idf-shims"
New-Item -ItemType Directory -Force -Path $shimDir | Out-Null
Remove-Item (Join-Path $shimDir "as.exe") -Force -ErrorAction SilentlyContinue
Remove-Item (Join-Path $shimDir "ld.exe") -Force -ErrorAction SilentlyContinue
Set-Content -Path (Join-Path $shimDir "as.bat") -Encoding ascii -Value @"
@echo off
"$xtensaBin\xtensa-esp32s3-elf-as.exe" %*
exit /b %ERRORLEVEL%
"@
Set-Content -Path (Join-Path $shimDir "ld.bat") -Encoding ascii -Value @"
@echo off
"$xtensaBin\xtensa-esp32s3-elf-ld.exe" %*
exit /b %ERRORLEVEL%
"@
$env:PATH = "$shimDir;$xtensaBin\..\lib\bfd-plugins;$env:PATH"

Set-Location $PSScriptRoot

# On old lab checkouts the Wi-Fi text file supplied the normal configuration.
# A machine-local network profile is picked up directly by the CMake project.
$wifiFile = Join-Path $PSScriptRoot "..\Wifi3.txt"
if (-not (Test-Path $wifiFile)) {
    $wifiFile = Join-Path $PSScriptRoot "..\Wifi2.txt"
}
if ((Test-Path $wifiFile) -and -not (Test-Path -LiteralPath (Join-Path $PSScriptRoot 'main\network.local.h'))) {
    idf.py -D IDF_TARGET=esp32s3 reconfigure
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    $wifiLines = Get-Content $wifiFile
    $ssid = ($wifiLines | Where-Object { $_ -match '^SSID:' }) -replace '^SSID:', ''
    $password = ($wifiLines | Where-Object { $_ -match '^password:' }) -replace '^password:', ''
    $sdkconfig = Get-Content "sdkconfig" -Raw
    $sdkconfig = $sdkconfig -replace 'CONFIG_ICEBREAKER_WIFI_SSID="[^"]*"', ('CONFIG_ICEBREAKER_WIFI_SSID="' + $ssid + '"')
    $sdkconfig = $sdkconfig -replace 'CONFIG_ICEBREAKER_WIFI_PASSWORD="[^"]*"', ('CONFIG_ICEBREAKER_WIFI_PASSWORD="' + $password + '"')
    $sdkconfig = $sdkconfig -replace 'CONFIG_ICEBREAKER_GATEWAY_URI="[^"]*"', 'CONFIG_ICEBREAKER_GATEWAY_URI="ws://192.168.137.1:8765"'
    Set-Content "sdkconfig" -Value $sdkconfig -NoNewline
}
idf.py -D IDF_TARGET=esp32s3 -D ICEBREAKER_TEXT_UI_TEST=OFF build
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

if ($Flash) {
    idf.py -p $Port flash monitor
}
