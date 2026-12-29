param(
    [switch]$Mock,
    [string]$Proxy,
    [ValidateSet('bailian', 'siliconflow')][string]$Provider = 'bailian',
    [string[]]$ListenAddress = @('0.0.0.0'),
    [ValidateRange(1, 65535)][int]$Port = 8765
)
$ErrorActionPreference = 'Stop'
$env:ICEBREAKER_MOCK = if ($Mock) { '1' } else { '0' }
$env:ICEBREAKER_PROVIDER = $Provider
if ($PSBoundParameters.ContainsKey('Proxy')) {
    $env:ICEBREAKER_PROXY_URL = $Proxy
}
if ($Provider -eq 'bailian') {
    $env:DASHSCOPE_ASR_MODEL = 'qwen3-asr-flash'
    $env:DASHSCOPE_LLM_MODEL = 'qwen-flash'
    $env:DASHSCOPE_TTS_MODEL = 'qwen3-tts-flash'
    $env:DASHSCOPE_TTS_VOICE = 'Cherry'
} else {
    $env:SILICONFLOW_ASR_MODEL = 'FunAudioLLM/SenseVoiceSmall'
    $env:SILICONFLOW_MODEL = 'Qwen/Qwen2.5-7B-Instruct'
}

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
