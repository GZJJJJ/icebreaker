param(
    [switch]$Mock,
    [string]$Proxy,
    [string[]]$ListenAddress = @('0.0.0.0'),
    [ValidateRange(1, 65535)][int]$Port = 8765
)
$ErrorActionPreference = 'Stop'
$env:ICEBREAKER_MOCK = if ($Mock) { '1' } else { '0' }
if ($PSBoundParameters.ContainsKey('Proxy')) {
    $env:ICEBREAKER_PROXY_URL = $Proxy
}
$env:SILICONFLOW_ASR_MODEL = 'FunAudioLLM/SenseVoiceSmall'
$env:SILICONFLOW_MODEL = 'deepseek-ai/DeepSeek-R1-0528-Qwen3-8B'

$python = Join-Path $PSScriptRoot '.venv\Scripts\python.exe'
if (-not (Test-Path $python)) { throw 'Run .\gateway\bootstrap.ps1 first.' }
& $python (Join-Path $PSScriptRoot 'check_env.py')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
$serverArgs = @('--port', $Port)
foreach ($address in $ListenAddress) {
    $serverArgs += @('--host', $address)
}
& $python -u (Join-Path $PSScriptRoot 'server.py') @serverArgs
exit $LASTEXITCODE
