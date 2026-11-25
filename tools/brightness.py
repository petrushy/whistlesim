"""Brightness against breath: how each harmonic changes with the breath, recording against model.

Usage: brightness.py <recording.wav> <warbl.csv> <model.wav> [<more recording/csv/model sets>]...

The model renderings must be on their recording's timeline, played with its measured breath:
WhistleCheck swell <wav> <preset> pressure=<csv> breath=0 tune wav=<prefix> (its "-tune.wav").
Several takes can be given in groups of three; their frames are pooled.

Every 50 ms (a 100 ms window) the pitch and harmonics H2-H8 (dB relative to the fundamental) are
measured in both. A frame counts when both play the same note steadily (the same note in the
frames before and after, clear pitch, within 40 dB of the loudest). Per note, a straight line is
fitted to each harmonic against log2 of the measured breath: its slope is the change in dB per
doubling of breath. "Bright" is the mean of H5-H8.

Needs numpy and scipy.
"""

import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import attacks  # noqa: E402

HOP = 0.05  # s between frames
WINDOW = 0.1  # s analysed per frame
HARMONICS = range(2, 9)  # H2..H8
FIRST_OCTAVE_BELOW_HZ = 1150
SHORTEST_BREATH_SPAN = 1.25  # A note needs breaths at least this far apart (ratio) to fit a slope
FEWEST_FRAMES = 8


def harmonic_levels(window, rate, fundamental):
    """Harmonics 2..8 relative to the fundamental (dB), from the spectrum's peak near each."""
    spectrum = np.abs(np.fft.rfft(window * np.hanning(len(window))))
    frequencies = np.fft.rfftfreq(len(window), 1 / rate)
    peaks = []
    for k in [1, *HARMONICS]:
        band = (frequencies > k * fundamental * 0.97) & (frequencies < k * fundamental * 1.03)
        peaks.append(spectrum[band].max() if band.any() else 1e-12)
    return 20 * np.log10(np.array(peaks[1:]) / (peaks[0] + 1e-20) + 1e-12)


def frames_of(samples, rate, times):
    """Per frame: (note name, fundamental Hz, level dB) or None when no clear pitch."""
    result = []
    for at in times:
        window = samples[int(at * rate) : int((at + WINDOW) * rate)]
        if len(window) < WINDOW * rate * 0.9:
            result.append(None)
            continue
        hz, clarity = attacks.pitch(window, rate)
        level = 20 * np.log10(np.sqrt(np.mean(window**2)) + 1e-12)
        result.append((attacks.name(hz)[0], hz, level) if hz > 0 and clarity > 0.85 else None)
    return result


def steady(frames, i):
    """A frame whose note is also heard in the frames on either side of it."""
    if i == 0 or i >= len(frames) - 1 or frames[i] is None:
        return False
    neighbours = (frames[i - 1], frames[i + 1])
    return all(other is not None and other[0] == frames[i][0] for other in neighbours)


def collect(recording, csv, model_path, rows):
    rate, samples = attacks.load_wav(recording)
    model_rate, model = attacks.load_wav(model_path)
    pressure_ms, pressure_pa = attacks.load_csv(csv)
    offset, slope, _, _ = attacks.align(samples, rate, pressure_ms, pressure_pa)
    times = np.arange(0.0, len(samples) / rate - WINDOW, HOP)
    recorded = frames_of(samples, rate, times)
    modelled = frames_of(model, model_rate, times)
    loudest_recorded = max(frame[2] for frame in recorded if frame)
    loudest_model = max(frame[2] for frame in modelled if frame)
    for i, at in enumerate(times):
        if not (steady(recorded, i) and steady(modelled, i)):
            continue
        note, recorded_hz, recorded_level = recorded[i]
        if modelled[i][0] != note:
            continue  # The model plays another note here
        if recorded_level < loudest_recorded - 40 or modelled[i][2] < loudest_model - 40:
            continue
        middle = offset + slope * (at + WINDOW / 2) * 1000
        breath = np.interp(middle, pressure_ms, pressure_pa)
        if breath <= 20:
            continue
        window_recorded = samples[int(at * rate) : int((at + WINDOW) * rate)]
        window_model = model[int(at * model_rate) : int((at + WINDOW) * model_rate)]
        rows.append(
            {
                "note": note,
                "hz": recorded_hz,
                "breath": breath,
                "recorded": harmonic_levels(window_recorded, rate, recorded_hz),
                "model": harmonic_levels(window_model, model_rate, modelled[i][1]),
            }
        )


def slopes(log_breath, levels):
    """dB per doubling of breath for each harmonic (a straight-line fit), and the mean levels."""
    fitted = [np.polyfit(log_breath, levels[:, k], 1)[0] for k in range(levels.shape[1])]
    return np.array(fitted), levels.mean(axis=0)


def report(rows):
    notes = sorted(
        {row["note"] for row in rows},
        key=lambda n: np.median([row["hz"] for row in rows if row["note"] == n]),
    )
    header = " ".join(f"H{k:<4}" for k in HARMONICS)
    print(f"dB per doubling of breath, H2-H8 ({header}), and bright (mean H5-H8)")
    by_octave = {1: [], 2: []}
    for note in notes:
        members = [row for row in rows if row["note"] == note]
        breath = np.array([row["breath"] for row in members])
        if len(members) < FEWEST_FRAMES or breath.max() / breath.min() < SHORTEST_BREATH_SPAN:
            continue
        log_breath = np.log2(breath)
        recorded_slopes, recorded_mean = slopes(
            log_breath, np.array([r["recorded"] for r in members])
        )
        model_slopes, model_mean = slopes(log_breath, np.array([r["model"] for r in members]))
        octave = 1 if np.median([row["hz"] for row in members]) < FIRST_OCTAVE_BELOW_HZ else 2
        by_octave[octave].append((recorded_slopes, model_slopes, recorded_mean, model_mean))
        low, high = np.percentile(breath, [10, 90])
        print(f"\n{note:4} {len(members):4d} frames, breath {low:4.0f}-{high:4.0f} Pa")
        for label, values in (("recording", recorded_slopes), ("model", model_slopes)):
            text = " ".join(f"{value:+5.1f}" for value in values)
            print(f"   {label:9} slope {text}   bright {values[3:].mean():+5.1f}")
        for label, values in (("recording", recorded_mean), ("model", model_mean)):
            text = " ".join(f"{value:5.0f}" for value in values)
            print(f"   {label:9} level {text}")

    print("\nMedians per octave (slopes in dB per doubling of breath; levels in dB re H1):")
    for octave, entries in by_octave.items():
        if not entries:
            continue
        recorded_slopes = np.median([e[0] for e in entries], axis=0)
        model_slopes = np.median([e[1] for e in entries], axis=0)
        recorded_mean = np.median([e[2] for e in entries], axis=0)
        model_mean = np.median([e[3] for e in entries], axis=0)
        print(f"  octave {octave} ({len(entries)} notes)")
        print(
            f"     slope  recording {' '.join(f'{v:+5.1f}' for v in recorded_slopes)}"
            f"   bright {recorded_slopes[3:].mean():+5.1f}"
        )
        print(
            f"     slope  model     {' '.join(f'{v:+5.1f}' for v in model_slopes)}"
            f"   bright {model_slopes[3:].mean():+5.1f}"
        )
        print(f"     level  recording {' '.join(f'{v:5.0f}' for v in recorded_mean)}")
        print(f"     level  model     {' '.join(f'{v:5.0f}' for v in model_mean)}")


def main():
    arguments = sys.argv[1:]
    if len(arguments) < 3 or len(arguments) % 3:
        print(__doc__)
        return
    rows = []
    for i in range(0, len(arguments), 3):
        collect(arguments[i], arguments[i + 1], arguments[i + 2], rows)
    report(rows)


if __name__ == "__main__":
    main()
