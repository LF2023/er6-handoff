# ASCII-only PowerShell script: reads UTF-8 text files, synthesizes 24 kHz/16-bit/mono WAV via
# the installed zh-CN SAPI voice (Microsoft Huihui Desktop).
param([string]$VoiceDir, [string]$OutDir, [int]$Rate = 1)
Add-Type -AssemblyName System.Speech
Add-Type -AssemblyName System
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$fmt = New-Object System.Speech.AudioFormat.SpeechAudioFormatInfo(24000, [System.Speech.AudioFormat.AudioBitsPerSample]::Sixteen, [System.Speech.AudioFormat.AudioChannel]::Mono)
foreach ($name in @("snd_boot", "snd_installing", "snd_done", "snd_already")) {
    $txt = [System.IO.File]::ReadAllText((Join-Path $VoiceDir ($name + ".txt")), [System.Text.Encoding]::UTF8).Trim()
    $synth = New-Object System.Speech.Synthesis.SpeechSynthesizer
    $synth.SelectVoice("Microsoft Huihui Desktop")
    $synth.Rate = $Rate
    $synth.Volume = 100
    $wav = Join-Path $OutDir ($name + ".wav")
    $synth.SetOutputToWaveFile($wav, $fmt)
    $synth.Speak($txt)
    $synth.Dispose()
    Write-Output ("{0}: {1} bytes" -f $name, (Get-Item $wav).Length)
}
