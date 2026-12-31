"""Tone stability on a live breath: the recording against models played with its measured breath.

Usage: stability.py <recording.wav> <warbl.csv> <model.wav>...

For each held note of the recording (2 s or longer), the wobble of its pitch (cents) and level (dB)
over its middle, with the slow drift removed (a 200 ms moving average). The model renderings must
be on the recording's timeline: WhistleCheck swell <wav> <preset> pressure=<csv> breath=0 tune
wav=<prefix>. The breath's own wobble (%) is listed for reference.

A model that turns the breath's small fluctuations into more wobble than the real whistle does
shows up here, which the steady or smoothly swept checks (transition, glide, breath) can't see.
Needs numpy and scipy.
"""

import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import attacks  # noqa: E402

HOP = 0.01  # s between measurements
TREND_FRAMES = 20  # The slow drift: a moving average over 20 x 10 ms
LEVEL_UNSTEADY_DB = (
    0.3  # A note is unsteady when it wobbles over twice the recording's and over this
)
PITCH_UNSTEADY_CENTS = 2.0


def detrended_rms(values):
    """RMS of the values around their moving average (the fast wobble, without the slow drift)."""
    values = np.asarray(values, float)
    values = values[np.isfinite(values)]
    if len(values) < 3 * TREND_FRAMES:
        return np.nan
    trend = np.convolve(values, np.ones(TREND_FRAMES) / TREND_FRAMES, mode="same")
    wobble = (values - trend)[TREND_FRAMES:-TREND_FRAMES]
    return float(np.sqrt(np.mean(wobble**2)))


def level_and_pitch(samples, rate, start, end, fundamental):
    """Level (dB) and pitch (cents from the fundamental) every 10 ms, over 40 ms windows."""
    levels, cents = [], []
    for at in np.arange(start, end - 0.04, HOP):
        window = samples[int(at * rate) : int((at + 0.04) * rate)]
        levels.append(20 * np.log10(np.sqrt(np.mean(window**2)) + 1e-12))
        hz, clarity = attacks.pitch(
            window, rate, lowest_hz=fundamental * 0.7, highest_hz=fundamental * 1.4
        )
        cents.append(1200 * np.log2(hz / fundamental) if hz > 0 and clarity > 0.7 else np.nan)
    return np.array(levels), np.array(cents)


def percentile(values, share):
    values = np.asarray(values, float)
    return np.nanpercentile(values, share) if np.isfinite(values).any() else np.nan


def main():
    if len(sys.argv) < 4:
        print(__doc__)
        return
    recording, csv, model_paths = sys.argv[1], sys.argv[2], sys.argv[3:]
    rate, samples = attacks.load_wav(recording)
    pressure_ms, pressure_pa = attacks.load_csv(csv)
    offset, slope, _, _ = attacks.align(samples, rate, pressure_ms, pressure_pa)
    events, _, _ = attacks.find_events(samples, rate)
    models = [attacks.load_wav(path) for path in model_paths]
    names = [os.path.basename(path).replace("-tune.wav", "") for path in model_paths]

    header = " | ".join(f"{name[:16]:>16}: cents    dB" for name in names)
    print(f"{'note':4} {'at (s)':>6} {'breath %':>8} | recording: cents    dB | {header}")
    wobbles = [([], []) for _ in range(len(models) + 1)]  # (pitch, level) per source
    for start, end in events:
        if end - start < 2.0:
            continue
        middle_start, middle_end = start + 0.5, end - 0.3
        reference = samples[int((middle_start + 0.5) * rate) : int((middle_start + 0.6) * rate)]
        fundamental, _ = attacks.pitch(reference, rate)
        if fundamental <= 0:
            continue
        note, _ = attacks.name(fundamental)
        times = np.arange(middle_start, middle_end, HOP)
        breath = np.interp(offset + slope * times * 1000, pressure_ms, pressure_pa)
        breath_wobble = detrended_rms(breath) / max(1.0, np.mean(breath)) * 100

        row = []
        for source_rate, source in [(rate, samples)] + models:
            levels, cents = level_and_pitch(
                source, source_rate, middle_start, middle_end, fundamental
            )
            row.append((detrended_rms(cents), detrended_rms(levels)))
        for (pitch_wobble, level_wobble), (pitches, levels) in zip(row, wobbles):
            pitches.append(pitch_wobble)
            levels.append(level_wobble)
        models_text = " | ".join(f"{'':16}  {c:5.2f} {d:5.2f}" for c, d in row[1:])
        print(
            f"{note:4} {start:6.1f} {breath_wobble:8.2f} | "
            f"           {row[0][0]:5.2f} {row[0][1]:5.2f} | {models_text}"
        )

    recorded_pitch, recorded_level = (np.array(values) for values in wobbles[0])
    print(
        f"\nwobble (median / 90th percentile): recording "
        f"{percentile(recorded_pitch, 50):.2f} / {percentile(recorded_pitch, 90):.2f} c, "
        f"{percentile(recorded_level, 50):.2f} / {percentile(recorded_level, 90):.2f} dB"
    )
    # The median says how steady a typical note is; the notes that wobble far more than the real
    # ones are what a player hears as unstable.
    for name, (pitches, levels) in zip(names, wobbles[1:]):
        pitches, levels = np.array(pitches), np.array(levels)
        unsteady_level = int(np.sum((levels > 2 * recorded_level) & (levels > LEVEL_UNSTEADY_DB)))
        unsteady_pitch = int(
            np.sum((pitches > 2 * recorded_pitch) & (pitches > PITCH_UNSTEADY_CENTS))
        )
        print(
            f"  {name:24} {percentile(pitches, 50):.2f} / {percentile(pitches, 90):.2f} c, "
            f"{percentile(levels, 50):.2f} / {percentile(levels, 90):.2f} dB; "
            f"unsteady notes: level {unsteady_level}, pitch {unsteady_pitch} of {len(levels)}"
        )


if __name__ == "__main__":
    main()
