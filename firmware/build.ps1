param(
    [switch]$Flash,
    [string]$Port = "COM4",
    [switch]$Standalone,
    [string]$GatewayUri = ""
)

$ErrorActionPreference = "Stop"

function Set-SdkconfigString {
    param([string]$Path, [string]$Key, [string]$Value)
    $raw = if (Test-Path $Path) { Get-Content $Path -Raw } else { "" }
    $escaped = $Value.Replace('\', '\\').Replace('"', '\"')
    $line = "${Key}=`"$escaped`""
    if ($raw -match "(?m)^$([regex]::Escape($Key))=.*$") {
        $raw = [regex]::Replace($raw, "(?m)^$([regex]::Escape($Key))=.*$", [System.Text.RegularExpressions.MatchEvaluator]{ param($m) $line })
    } else {
        if ($raw -and -not $raw.EndsWith("`n")) { $raw += "`n" }
        $raw += "$line`n"
    }
    Set-Content -Path $Path -Value $raw -NoNewline
}

function Read-CloudApiKey {
    if ($env:DASHSCOPE_API_KEY) { return $env:DASHSCOPE_API_KEY.Trim() }
    $apiFile = Join-Path $PSScriptRoot "..\API.txt"
    if (Test-Path $apiFile) {
        foreach ($line in Get-Content $apiFile -Encoding UTF8) {
            $low = $line.ToLowerInvariant()
            if ($low.Contains("百炼") -or $low.Contains("阿里") -or $low.Contains("dashscope") -or $low.Contains("aliyun") -or $low.Contains("bailian")) {
                foreach ($sep in @([char]0xFF1A, ':')) {
                    $idx = $line.IndexOf($sep)
                    if ($idx -ge 0) {
                        return @{ Provider = "bailian"; Key = $line.Substring($idx + 1).Trim() }
                    }
                }
            }
        }
    }
    if ($env:SILICONFLOW_API_KEY) { return @{ Provider = "siliconflow"; Key = $env:SILICONFLOW_API_KEY.Trim() } }
    if (Test-Path $apiFile) {
        foreach ($line in Get-Content $apiFile -Encoding UTF8) {
            if ($line.ToLowerInvariant().Contains("siliconflow")) {
                foreach ($sep in @([char]0xFF1A, ':')) {
                    $idx = $line.IndexOf($sep)
                    if ($idx -ge 0) {
                        return @{ Provider = "siliconflow"; Key = $line.Substring($idx + 1).Trim() }
                    }
                }
            }
        }
    }
    return @{ Provider = ""; Key = "" }
}

function Apply-ModeSdkconfig {
    param([string]$SdkPath)
    if ($Standalone) {
        Set-SdkconfigString -Path $SdkPath -Key "CONFIG_ICEBREAKER_GATEWAY_URI" -Value ""
        $cloud = Read-CloudApiKey
        if ($cloud -is [string]) {
            $cloud = @{ Provider = "bailian"; Key = $cloud }
        }
        if ($cloud.Key) {
            Set-SdkconfigString -Path $SdkPath -Key "CONFIG_ICEBREAKER_SILICONFLOW_API_KEY" -Value $cloud.Key
        }
        if ($cloud.Provider -eq "bailian") {
            Set-SdkconfigString -Path $SdkPath -Key "CONFIG_ICEBREAKER_ASR_MODEL" -Value "qwen3-asr-flash"
            Set-SdkconfigString -Path $SdkPath -Key "CONFIG_ICEBREAKER_LLM_MODEL" -Value "qwen-flash"
            Set-SdkconfigString -Path $SdkPath -Key "CONFIG_ICEBREAKER_TTS_MODEL" -Value "qwen3-tts-flash"
            Set-SdkconfigString -Path $SdkPath -Key "CONFIG_ICEBREAKER_TTS_VOICE" -Value "Cherry"
        }
    } elseif ($GatewayUri) {
        Set-SdkconfigString -Path $SdkPath -Key "CONFIG_ICEBREAKER_GATEWAY_URI" -Value $GatewayUri
    }
}

# Use the currently activated ESP-IDF installation and the project's saved menuconfig.
if ($env:IDF_PATH -and $env:IDF_PYTHON_ENV_PATH) {
    $idf = Join-Path $env:IDF_PATH 'tools\idf.py'
    $interpreter = Join-Path $env:IDF_PYTHON_ENV_PATH 'Scripts\python.exe'
    Push-Location -LiteralPath $PSScriptRoot
    try {
        if ($Standalone -or $GatewayUri) {
            Apply-ModeSdkconfig -SdkPath (Join-Path $PSScriptRoot "sdkconfig")
        }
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

if ((Test-Path "build") -and -not (Test-Path "build\CMakeCache.txt")) {
    Remove-Item "build" -Recurse -Force
}

idf.py set-target esp32s3

# Keep local test credentials out of source files. When Wifi2.txt/Wifi3.txt exists in
# the project root, apply its hotspot values after set-target regenerates
# sdkconfig. The values are still embedded in the test firmware image.
$sdkPath = Join-Path $PSScriptRoot "sdkconfig"
$wifiFile = Join-Path $PSScriptRoot "..\Wifi3.txt"
if (-not (Test-Path $wifiFile)) {
    $wifiFile = Join-Path $PSScriptRoot "..\Wifi2.txt"
}
if (Test-Path $wifiFile) {
    $wifiLines = Get-Content $wifiFile
    $ssid = ($wifiLines | Where-Object { $_ -match '^SSID:' }) -replace '^SSID:', ''
    $password = ($wifiLines | Where-Object { $_ -match '^password:' }) -replace '^password:', ''
    Set-SdkconfigString -Path $sdkPath -Key "CONFIG_ICEBREAKER_WIFI_SSID" -Value $ssid
    Set-SdkconfigString -Path $sdkPath -Key "CONFIG_ICEBREAKER_WIFI_PASSWORD" -Value $password
    if (-not $Standalone -and -not $GatewayUri) {
        Set-SdkconfigString -Path $sdkPath -Key "CONFIG_ICEBREAKER_GATEWAY_URI" -Value "ws://192.168.137.1:8765"
    }
}
Apply-ModeSdkconfig -SdkPath $sdkPath
idf.py -D ICEBREAKER_TEXT_UI_TEST=OFF reconfigure
idf.py -D ICEBREAKER_TEXT_UI_TEST=OFF build

if ($Flash) {
    idf.py -p $Port flash monitor
}
