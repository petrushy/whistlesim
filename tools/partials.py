"""Attacks partial by partial: the fundamental, octave and third harmonic through the first 300 ms.

Usage: partials.py <prefix>.pkl <recording.wav> <model-follow.wav>... [plot=<file.png>]

<prefix>.pkl is attack_compare.py's; the model renderings are its "-follow.wav" files, on the
recording's timeline. Each partial's level is followed by a complex Morlet wavelet (6 cycles at
that partial's frequency: ~10 ms at a D5's fundamental, shorter for the harmonics), every 1 ms.

Per attack and per source, relative to the note's steady fundamental:
  growth        the fundamental's growth (dB/ms) from 40 to 10 dB below its steady level
  at -20 dB     when the fundamental reaches 20 dB below its steady level (ms from the attack)
  octave peak   the octave's highest level in the first 150 ms (dB; above 0 it outshines the note)
  octave on top how long the octave is above the fundamental while within 25 dB of the note (ms)
  under it      the fundamental's level at the octave's peak (dB): is the note growing beneath it?
  dip           the lowest total level once it has come within 3 dB of steady, up to 300 ms (dB)

Needs numpy and scipy (and matplotlib for plot=).
"""

import os
import pickle
import sys

import numpy as np
from scipy import signal

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import attacks  # noqa: E402

FIRST_OCTAVE_BELOW_HZ = 1150
SOFT_BREATH_RISE_MS = 40
STEADY_MS = (350, 550)  # Where a note's steady level is taken, after the attack
PARTIALS = {1: "fundamental", 2: "octave", 3: "third harmonic"}


def wavelet_level(samples, rate, frequency, cycles=6.0):
    """Amplitude at one frequency over time: |complex Morlet wavelet coefficient|."""
    width = cycles / (2 * np.pi * frequency)  # The Gaussian's standard deviation (s)
    times = np.arange(-4 * width, 4 * width, 1 / rate)
    wavelet = np.exp(2j * np.pi * frequency * times) * np.exp(-(times**2) / (2 * width**2))
    wavelet /= np.sum(np.abs(wavelet)) / 2  # A sinusoid's amplitude comes out as itself
    return np.abs(signal.fftconvolve(samples, wavelet, mode="same"))


def partial_tracks(samples, rate, start, fundamental, before=0.05, after=0.6, hop=0.001):
    """Levels (dB) of the first three partials around an attack, and their times (ms from start)."""
    clip = samples[int((start - before) * rate) : int((start + after) * rate)]
    step = int(hop * rate)
    tracks = {}
    for k in PARTIALS:
        tracks[k] = 20 * np.log10(wavelet_level(clip, rate, k * fundamental)[::step] + 1e-9)
    times_ms = (np.arange(len(tracks[1])) * hop - before) * 1000
    return times_ms, tracks


def first_index(condition):
    found = np.where(condition)[0]
    return found[0] if len(found) else None


def measures(times_ms, tracks):
    steady = (times_ms > STEADY_MS[0]) & (times_ms < STEADY_MS[1])
    steady_fundamental = np.median(tracks[1][steady])
    fundamental = tracks[1] - steady_fundamental
    octave = tracks[2] - steady_fundamental
    result = {"growth": np.nan, "at_minus_20": np.nan}

    low = first_index(fundamental > -40)
    if low is not None:
        high = first_index(fundamental[low:] > -10)
        middle = first_index(fundamental[low:] > -20)
        if high:
            span = max(1.0, times_ms[low + high] - times_ms[low])
            result["growth"] = (fundamental[low + high] - fundamental[low]) / span
        if middle is not None:
            result["at_minus_20"] = times_ms[low + middle]

    early = (times_ms > -10) & (times_ms < 150)
    peak = np.where(early)[0][np.argmax(octave[early])]
    result["octave_peak"] = float(octave[peak])
    result["under"] = float(fundamental[peak])
    on_top = early & (octave > fundamental) & (octave > -25)
    result["octave_on_top_ms"] = float(on_top.sum() * (times_ms[1] - times_ms[0]))

    total = 10 * np.log10(sum(10 ** (tracks[k] / 10) for k in PARTIALS))
    total -= np.median(total[steady])
    arrived = first_index(total > -3)
    result["dip"] = np.nan
    if arrived is not None:
        after = (np.arange(len(times_ms)) > arrived) & (times_ms < 300)
        if after.any():
            result["dip"] = float(np.min(total[after]))
    return result


def kind_of(attack):
    octave = 1 if attack["f0"] < FIRST_OCTAVE_BELOW_HZ else 2
    soft = attack.get("breath_rise_ms", 0) > SOFT_BREATH_RISE_MS
    return octave, soft


def print_results(rows, names):
    for row in rows:
        _, soft = row["kind"]
        print(f"{row['t']:6.1f} s {row['note']:4} ({'soft' if soft else 'sharp'})")
        for name in names:
            m = row[name]
            print(
                f"    {name[:22]:22} growth {m['growth']:5.2f} dB/ms, "
                f"-20 dB at {m['at_minus_20']:4.0f} ms, "
                f"octave peak {m['octave_peak']:+4.0f} dB, on top {m['octave_on_top_ms']:4.0f} ms, "
                f"under it {m['under']:+4.0f} dB, dip {m['dip']:+5.1f} dB"
            )
    groups = (
        ("first octave, sharp", (1, False)),
        ("first octave, soft", (1, True)),
        ("second octave, sharp", (2, False)),
    )
    for label, kind in groups:
        members = [row for row in rows if row["kind"] == kind]
        if not members:
            continue
        print(f"\n{label} ({len(members)}), medians:")
        for name in names:
            medians = {
                key: np.nanmedian([row[name][key] for row in members])
                for key in ("growth", "at_minus_20", "octave_on_top_ms", "under", "dip")
            }
            on_top = sum(1 for row in members if row[name]["octave_on_top_ms"] >= 10)
            print(
                f"  {name[:22]:22} growth {medians['growth']:.2f} dB/ms, "
                f"-20 dB at {medians['at_minus_20']:+4.0f} ms, "
                f"octave on top in {on_top}/{len(members)} "
                f"(median {medians['octave_on_top_ms']:3.0f} ms), "
                f"fundamental under its peak {medians['under']:+4.0f} dB, "
                f"dip {medians['dip']:+5.1f} dB"
            )


def plot_attacks(rows, names, path):
    import matplotlib

    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    chosen = [row for row in rows if row["kind"] == (1, False)][:6]
    chosen += [row for row in rows if row["kind"][0] == 2][:2]
    figure, axes = plt.subplots(
        len(chosen),
        len(names),
        figsize=(4.2 * len(names), 2.0 * len(chosen)),
        sharex=True,
        sharey=True,
    )
    colours = {1: "tab:blue", 2: "tab:orange", 3: "tab:green"}
    for i, row in enumerate(chosen):
        for j, name in enumerate(names):
            times_ms, tracks = row[name]["tracks"]
            steady = (times_ms > STEADY_MS[0]) & (times_ms < STEADY_MS[1])
            reference = np.median(tracks[1][steady])
            axis = axes[i][j]
            for k, label in PARTIALS.items():
                axis.plot(times_ms, tracks[k] - reference, color=colours[k], lw=1, label=label)
            axis.set_ylim(-60, 15)
            axis.set_xlim(-30, 300)
            axis.grid(alpha=0.3)
            if i == 0:
                axis.set_title(name)
            if j == 0:
                axis.set_ylabel(f"{row['note']} {row['t']:.0f} s\ndB")
    axes[0][0].legend(fontsize=7, loc="lower right")
    for axis in axes[-1]:
        axis.set_xlabel("ms from the attack")
    figure.tight_layout()
    figure.savefig(path, dpi=80)


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return
    pickle_path, recording = sys.argv[1], sys.argv[2]
    model_paths = [arg for arg in sys.argv[3:] if not arg.startswith("plot=")]
    plot_path = next((arg[len("plot=") :] for arg in sys.argv[3:] if arg.startswith("plot=")), None)
    with open(pickle_path, "rb") as file:
        recorded, _ = pickle.load(file)
    sources = [("recording", attacks.load_wav(recording))]
    sources += [(os.path.basename(path)[:22], attacks.load_wav(path)) for path in model_paths]
    names = [name for name, _ in sources]

    rows = []
    for attack in recorded:
        if attack["len"] < 0.7:
            continue  # Too short to have a steady level to compare with
        start = attack["t"] + (attack["t10"] if np.isfinite(attack["t10"]) else 0)
        row = {"t": attack["t"], "note": attack["note"], "kind": kind_of(attack)}
        for name, (rate, samples) in sources:
            times_ms, tracks = partial_tracks(samples, rate, start, attack["f0"])
            row[name] = measures(times_ms, tracks)
            row[name]["tracks"] = (times_ms, tracks)
        rows.append(row)

    print_results(rows, names)
    if plot_path:
        plot_attacks(rows, names, plot_path)


if __name__ == "__main__":
    main()
