# Own fire sounds, synthesized: crackle x3, flint-and-steel strike, extinguish hiss x3.
import sys
import numpy as np
import soundfile as sf
from scipy import signal

OUT = sys.argv[1]
SR = 44100

def bandpass(x, lo, hi, order=4):
    sos = signal.butter(order, [lo, hi], btype="band", fs=SR, output="sos")
    return signal.sosfilt(sos, x)

def lowpass(x, f, order=4):
    return signal.sosfilt(signal.butter(order, f, btype="low", fs=SR, output="sos"), x)

def highpass(x, f, order=4):
    return signal.sosfilt(signal.butter(order, f, btype="high", fs=SR, output="sos"), x)

def norm(x, peak):
    return x / (np.max(np.abs(x)) + 1e-9) * peak

def fade(x, ms_in=10, ms_out=60):
    n_in, n_out = int(SR * ms_in / 1000), int(SR * ms_out / 1000)
    x[:n_in] *= np.linspace(0, 1, n_in)
    x[-n_out:] *= np.linspace(1, 0, n_out)
    return x

def crackle(seed, seconds=2.6):
    rng = np.random.default_rng(seed)
    n = int(SR * seconds)
    # Body of the fire: soft low roar.
    roar = lowpass(rng.standard_normal(n), 380)
    roar = norm(roar, 0.22) * (0.8 + 0.2 * np.sin(np.linspace(0, 7, n) + seed))
    # Pops: short noise bursts with random brightness and loudness.
    pops = np.zeros(n)
    t = 0.0
    while True:
        t += rng.exponential(1 / 22.0)
        i = int(t * SR)
        if i >= n - 4000:
            break
        length = int(SR * rng.uniform(0.004, 0.025))
        burst = rng.standard_normal(length) * np.exp(-np.linspace(0, rng.uniform(5, 12), length))
        lo = rng.uniform(900, 2500)
        burst = bandpass(burst, lo, min(lo * rng.uniform(2.5, 5), 16000), order=2)
        pops[i:i + length] += burst * rng.uniform(0.15, 1.0) ** 2
    pops = norm(pops, 0.75)
    return fade(roar + pops, 60, 250)

def strike():
    rng = np.random.default_rng(5)
    n = int(SR * 0.42)
    t = np.arange(n) / SR
    scrape = bandpass(rng.standard_normal(n), 2200, 9000) * np.exp(-t / 0.045)
    ring = sum(a * np.sin(2 * np.pi * f * t) for f, a in [(3150, 1.0), (4720, 0.6), (6890, 0.35)])
    ring *= np.exp(-t / 0.09) * 0.25
    click = np.zeros(n)
    click[:220] = rng.standard_normal(220) * np.exp(-np.linspace(0, 6, 220))
    return fade(norm(scrape + ring + 0.6 * click, 0.85), 1, 80)

def hiss(seed):
    rng = np.random.default_rng(100 + seed)
    seconds = 0.55 + 0.15 * seed
    n = int(SR * seconds)
    t = np.arange(n) / SR
    env = (1 - np.exp(-t / 0.012)) * np.exp(-t / (0.16 + 0.05 * seed))
    x = highpass(rng.standard_normal(n), 2800) * env
    x += 0.25 * bandpass(rng.standard_normal(n), 600, 1800) * env  # a little body
    return fade(norm(x, 0.7), 2, 60)

def loud(x, rms):
    # Scale to a target loudness, soft-limited (Vorbis overshoots a little).
    x = x * (rms / (np.sqrt(np.mean(x ** 2)) + 1e-9))
    return 0.8 * np.tanh(x / 0.8)

for i in range(3):
    sf.write(f"{OUT}/fire_crackle.{i + 1}.ogg", loud(crackle(i + 1), 0.20), SR, format="OGG", subtype="VORBIS")
    sf.write(f"{OUT}/fire_extinguish.{i + 1}.ogg", loud(hiss(i), 0.20), SR, format="OGG", subtype="VORBIS")
sf.write(f"{OUT}/flint_and_steel.ogg", loud(strike(), 0.07), SR, format="OGG", subtype="VORBIS")
