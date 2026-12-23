#!/usr/bin/env python3
"""Convert the TTS WAVs (24 kHz, 16-bit, mono) into left-aligned 32-bit mono PCM for the
xiaozhi NoAudioCodecSimplex I2S setup (I2S_DATA_BIT_WIDTH_32BIT, MONO/LEFT slot).
Trims leading/trailing silence, applies a light fade, scales amplitude.
Usage: wav2pcm.py <wav_dir> <out_dir> [gain=0.65] [silence_threshold=300]
"""
import sys, wave, struct
from pathlib import Path

wav_dir, out_dir = Path(sys.argv[1]), Path(sys.argv[2])
gain = float(sys.argv[3]) if len(sys.argv) > 3 else 0.65
thr = int(sys.argv[4]) if len(sys.argv) > 4 else 300
out_dir.mkdir(parents=True, exist_ok=True)

for name in ("snd_boot", "snd_installing", "snd_done", "snd_already"):
    w = wave.open(str(wav_dir / (name + ".wav")), "rb")
    assert w.getnchannels() == 1 and w.getsampwidth() == 2 and w.getframerate() == 24000, (
        name, w.getnchannels(), w.getsampwidth(), w.getframerate())
    n = w.getnframes()
    s = list(struct.unpack("<%dh" % n, w.readframes(n)))
    w.close()
    # trim silence
    a = 0
    while a < n and abs(s[a]) < thr:
        a += 1
    b = n
    while b > a and abs(s[b - 1]) < thr:
        b -= 1
    s = s[a:b]
    # add 30 ms padding each side
    pad = [0] * 720
    s = pad + s + pad
    m = len(s)
    fade = 240  # 10 ms
    out = bytearray()
    for i, v in enumerate(s):
        x = v
        if i < fade:
            x = x * i // fade
        elif i > m - fade:
            x = x * (m - 1 - i) // fade
        x = int(x * gain)
        if x > 32767: x = 32767
        if x < -32768: x = -32768
        out += struct.pack("<i", x << 16)
    (out_dir / (name + ".pcm")).write_bytes(bytes(out))
    print(f"{name}: {m/24000:.2f}s {len(out)} bytes")
