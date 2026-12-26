"""Edit the four recordings in Nature.wav into seamless mono Wwise loops."""
from array import array
from math import cos, exp, pi, sin, sqrt, tanh
from pathlib import Path
import wave

ROOT = Path(__file__).resolve().parent
RATE = 48000
SFX = ROOT.parent / "Wwise" / "Originals" / "SFX"


def make_loop(recording, name, start, end, level, cutoff):
    recording.setpos(round(start * RATE))
    raw = array("h", recording.readframes(round((end - start) * RATE)))
    samples = [(a + b) / 65536 for a, b in zip(raw[::2], raw[1::2])]

    # Roll off high-frequency hiss before joining the two ends.
    alpha = 1 - exp(-2 * pi * cutoff / RATE)
    previous = samples[0]
    for i, sample in enumerate(samples):
        previous += alpha * (sample - previous)
        samples[i] = previous

    # Crossfade the tail into the head. The join then falls between adjacent samples.
    fade = RATE // 2
    for i in range(fade):
        angle = pi * i / (2 * (fade - 1))
        samples[i] = samples[i - fade] * cos(angle) + samples[i] * sin(angle)
    del samples[-fade:]

    # Preserve the natural dynamics while softening sharp crackles and droplets.
    rms = sqrt(sum(x * x for x in samples) / len(samples))
    gain = 10 ** (level / 20) / rms
    pcm = array("h", (round(11000 * tanh(x * gain * 32767 / 11000)) for x in samples))
    with wave.open(str(SFX / (name + ".wav")), "wb") as output:
        output.setparams((1, 2, RATE, 0, "NONE", ""))
        output.writeframes(pcm.tobytes())


with wave.open(str(ROOT / "Nature.wav"), "rb") as recording:
    if recording.getparams()[:3] != (2, 2, RATE) or recording.getnframes() < 36 * RATE:
        raise ValueError("Expected a 36-second stereo 48 kHz / 16-bit recording")
    make_loop(recording, "Global", 1.0, 8.6, -36, 3200)
    make_loop(recording, "Stream", 10.8, 16.3, -28, 3500)
    make_loop(recording, "Waves", 18.5, 25.9, -30, 1300)
    make_loop(recording, "Fire", 27.4, 35.7, -30, 4200)

