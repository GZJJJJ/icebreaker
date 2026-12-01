param(
    [switch]$Mock,
    [switch]$NoHandsFree,
    [string]$SerialPort,
    [string]$Proxy,
    [string[]]$ListenAddress = @('0.0.0.0'),
    [ValidateRange(1, 65535)][int]$Port = 8765
)
$ErrorActionPreference = 'Stop'
$env:ICEBREAKER_MOCK = if ($Mock) { '1' } else { '0' }
if ($PSBoundParameters.ContainsKey('Proxy')) {
    $env:ICEBREAKER_PROXY_URL = $Proxy
}

$python = Join-Path $PSScriptRoot '.venv\Scripts\python.exe'
if (-not (Test-Path $python)) { throw 'Run .\gateway\bootstrap.ps1 first.' }
$checkArgs = @()
if (-not $Mock) { $checkArgs += '--providers' }
& $python (Join-Path $PSScriptRoot 'check_env.py') @checkArgs
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
$serverArgs = @('--port', $Port)
if ($NoHandsFree) { $serverArgs += '--no-hands-free' }
if (-not $PSBoundParameters.ContainsKey('SerialPort')) {
    $SerialPort = $env:ICEBREAKER_SERIAL_PORT
    $settings = Join-Path $PSScriptRoot '..\.env'
    if (-not $SerialPort -and (Test-Path -LiteralPath $settings)) {
        foreach ($line in [IO.File]::ReadLines($settings)) {
            if ($line -match '^\s*ICEBREAKER_SERIAL_PORT\s*=\s*(COM\d+)\s*$') {
                $SerialPort = $Matches[1]
                break
            }
        }
    }
}
if ($SerialPort) {
    $serverArgs += @('--serial-port', $SerialPort)
    if (-not $PSBoundParameters.ContainsKey('ListenAddress')) { $ListenAddress = @('127.0.0.1') }
}
foreach ($address in $ListenAddress) {
    $serverArgs += @('--host', $address)
}
& $python -u (Join-Path $PSScriptRoot 'server.py') @serverArgs
exit $LASTEXITCODE
