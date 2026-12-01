param([Parameter(Mandatory)][ValidateSet('recognize', 'control', 'probe', 'synthesize')][string]$Action,
      [string]$WakeWord, [string]$Commands, [string]$Prefixes, [string]$Controls)

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Speech
$data = [IO.MemoryStream]::new()
$speech = $null
try {
    [Console]::OpenStandardInput().CopyTo($data)
    $data.Position = 0
    if ($Action -ne 'synthesize') {
        $recognizer = [System.Speech.Recognition.SpeechRecognitionEngine]::InstalledRecognizers() |
            Where-Object { $_.Culture.Name -eq 'zh-CN' } | Select-Object -First 1
        if (-not $recognizer) { throw 'Missing Windows Chinese (Simplified) speech recognition.' }
        $speech = [System.Speech.Recognition.SpeechRecognitionEngine]::new($recognizer)
        $speech.LoadGrammar([System.Speech.Recognition.DictationGrammar]::new())
        if ($Action -eq 'probe') {
            $ready = [Text.Encoding]::ASCII.GetBytes('ready')
            [Console]::OpenStandardOutput().Write($ready, 0, $ready.Length)
            return
        }
        if ($Controls) {
            $builder = [System.Speech.Recognition.GrammarBuilder]::new()
            $builder.Culture = $recognizer.Culture
            $builder.Append([System.Speech.Recognition.Choices]::new([string[]]$Controls.Split('|')))
            $controlGrammar = [System.Speech.Recognition.Grammar]::new($builder)
            $controlGrammar.Name = 'device-control'
            $speech.LoadGrammar($controlGrammar)
        }
        if ($Commands) {
            # Keep free dictation active. A game phrase can be prefixed with the device's name.
            $fixed = [System.Speech.Recognition.GrammarBuilder]::new()
            $fixed.Culture = $recognizer.Culture
            $wake = [System.Speech.Recognition.GrammarBuilder]::new($WakeWord)
            $wake.Culture = $recognizer.Culture
            $fixed.Append($wake, 0, 1)
            $fixed.Append([System.Speech.Recognition.Choices]::new([string[]]($Commands.Split('|'))))
            $speech.LoadGrammar([System.Speech.Recognition.Grammar]::new($fixed))

            $continued = [System.Speech.Recognition.GrammarBuilder]::new()
            $continued.Culture = $recognizer.Culture
            $continued.Append($wake, 0, 1)
            $continued.Append([System.Speech.Recognition.Choices]::new([string[]]($Prefixes.Split('|'))))
            $continued.AppendDictation()
            $speech.LoadGrammar([System.Speech.Recognition.Grammar]::new($continued))
        }
        $speech.SetInputToWaveStream($data)
        # In standby, dictation competes with commands as a rejection grammar.
        # Only one complete, confident command may leave this worker.
        $phrases = while ($true) {
            try {
                $phrase = $speech.Recognize()
            } catch [System.InvalidOperationException] {
                # SAPI may detach an exhausted WAV stream after returning its last phrase.
                if ($data.Position -lt $data.Length) { throw }
                break
            }
            if (-not $phrase) { break }
            if ($Action -eq 'control' -and ($phrase.Grammar.Name -ne 'device-control' -or $phrase.Confidence -lt 0.65)) {
                return
            }
            $phrase.Text
        }
        if ($Action -eq 'control' -and @($phrases).Count -ne 1) { return }
        $answer = [Text.Encoding]::UTF8.GetBytes(($phrases -join ''))
        [Console]::OpenStandardOutput().Write($answer, 0, $answer.Length)
    } else {
        $speech = [System.Speech.Synthesis.SpeechSynthesizer]::new()
        $voice = $speech.GetInstalledVoices() |
            Where-Object { $_.Enabled -and $_.VoiceInfo.Culture.Name -eq 'zh-CN' } | Select-Object -First 1
        if (-not $voice) { throw 'Missing Windows Chinese (Simplified) desktop voice.' }
        $speech.SelectVoice($voice.VoiceInfo.Name)
        $format = [System.Speech.AudioFormat.SpeechAudioFormatInfo]::new(24000,
            [System.Speech.AudioFormat.AudioBitsPerSample]::Sixteen, [System.Speech.AudioFormat.AudioChannel]::Mono)
        $audio = [IO.MemoryStream]::new()
        try {
            $speech.SetOutputToAudioStream($audio, $format)
            $speech.Speak([Text.Encoding]::UTF8.GetString($data.ToArray()))
            $audio.Position = 0
            $audio.CopyTo([Console]::OpenStandardOutput())
        } finally {
            $audio.Dispose()
        }
    }
} finally {
    if ($speech) { $speech.Dispose() }
    $data.Dispose()
}
