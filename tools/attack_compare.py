"""Recorded attacks against model presets, played with the same breath.

Usage: attack_compare.py <recording.wav> <warbl.csv> <WhistleCheck> <prefix> <preset>[|<options>]...

Finds the recording's attacks (attacks.py), then plays each preset over the same stretches of the
recording with the measured breath, frame by frame as the app gets it (WhistleCheck swell
follow= breath=0), fingered as the recorded note. Both are measured the same way, and the
results are saved as <prefix>.pkl for attack_summary.py and partials.py.

A preset can carry WhistleCheck options after a "|", e.g.
"Golden (measured), holes|instrument=My.whistle breathx=2.4 gain=1.5".
Needs numpy and scipy.
"""

import os
import pickle
import subprocess
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import attacks  # noqa: E402

LOWEST_SECOND_OCTAVE_MIDI = 86  # D6: from here up, a note is fingered as the one an octave below


def low_register_name(fundamental):
    """The chart note to finger: second-octave notes use their low-register fingering."""
    midi = round(69 + 12 * np.log2(fundamental / 440))
    if midi >= LOWEST_SECOND_OCTAVE_MIDI:
        midi -= 12
    return f"{attacks.NOTE_NAMES[midi % 12]}{midi // 12 - 1}"


def find_recorded_attacks(samples, rate, pressure_at):
    recorded = []
    for start, end in attacks.find_events(samples, rate)[0]:
        attack = attacks.measure(samples, rate, start, end, pressure_at)
        attack["t"] = start
        attack["len"] = end - start
        recorded.append(attack)
    return recorded


def add_spans(recorded):
    """Each attack's stretch to play: from 0.3 s before it (after the previous one) to 1.2 s
    after it."""
    spans = []
    previous_end = 0.0
    for attack in recorded:
        span_start = max(previous_end + 0.01, attack["t"] - 0.3)
        span_end = attack["t"] + min(attack["len"], 1.2)
        attack["span"] = (span_start, span_end)
        attack["fingered"] = low_register_name(attack["f0"])
        spans.append(f"{attack['fingered']}@{span_start:.3f}-{span_end:.3f}")
        previous_end = span_end
    return spans


def render_and_measure(preset, recording, csv, whistlecheck, prefix, spans, recorded, pressure_at):
    """Play one preset over the spans and measure its attacks, in the recording's order."""
    name, _, options = preset.partition("|")
    tag = "".join(character for character in preset if character.isalnum())[:40]
    output = f"{prefix}-{tag}"
    command = [
        "nice", "-n", "19", whistlecheck, "swell", recording, name, f"pressure={csv}",
        "breath=0", "follow=" + ",".join(spans), f"wav={output}",
    ] + options.split()  # fmt: skip
    log = subprocess.run(command, capture_output=True, text=True).stdout
    with open(output + ".log", "w") as file:
        file.write(log)
    model_rate, model = attacks.load_wav(output + "-follow.wav")

    measured = []
    for attack in recorded:
        span_start, span_end = attack["span"]
        part = model[int(span_start * model_rate) : int(span_end * model_rate)]
        if len(part) == 0 or np.abs(part).max() < 1e-5:
            measured.append(None)  # The model stayed silent
            continue
        level = 20 * np.log10(attacks.envelope(part, model_rate, 0.002))
        first_loud = np.argmax(level > level.max() - 30)
        model_start = span_start + max(0, first_loud - 5) * 0.002
        if span_end - model_start < 0.3:
            measured.append(None)
            continue
        result = attacks.measure(model, model_rate, model_start, span_end, pressure_at)
        model_sound = model_start + result["t10"]
        recorded_sound = attack["t"] + attack["t10"]
        result["onset_vs_rec_ms"] = (model_sound - recorded_sound) * 1000
        measured.append(result)
    return measured


def formatted(value, spec):
    """value in the format, or blanks of the same width if it is missing."""
    if value is None or not np.isfinite(value):
        return " " * len(format(0, spec))
    return format(value, spec)


def describe(attack):
    sound = (
        f"rise {formatted(attack['rise_ms'], '4.0f')} ms, "
        f"overshoot {formatted(attack['overshoot_db'], '+5.1f')} dB, "
        f"settled {formatted(attack['settle_ms'], '4.0f')} ms, "
        f"other register {attack['chirp']:4d} ms {attack['chirp_to']:>4}, "
        f"chiff {formatted(attack['chiff'], '6.1f')} dB"
    )
    breath = (
        f"breath {formatted(attack.get('pa', np.nan), '5.0f')} Pa, "
        f"rise {formatted(attack.get('breath_rise_ms', np.nan), '4.0f')} ms, "
        f"peak x{formatted(attack.get('breath_peak', np.nan), '4.1f')}"
    )
    return breath, sound


def main():
    if len(sys.argv) < 6:
        print(__doc__)
        return
    recording, csv, whistlecheck, prefix = sys.argv[1:5]
    presets = sys.argv[5:]
    rate, samples = attacks.load_wav(recording)
    pressure_ms, pressure_pa = attacks.load_csv(csv)
    offset, slope, _, _ = attacks.align(samples, rate, pressure_ms, pressure_pa)
    pressure_at = attacks.nearest_pressure(pressure_ms, pressure_pa, offset, slope)

    recorded = find_recorded_attacks(samples, rate, pressure_at)
    spans = add_spans(recorded)
    results = {
        preset: render_and_measure(
            preset, recording, csv, whistlecheck, prefix, spans, recorded, pressure_at
        )
        for preset in presets
    }
    with open(prefix + ".pkl", "wb") as file:
        pickle.dump((recorded, results), file)

    for preset in presets:
        print(f"\n=== {preset}")
        for attack, model in zip(recorded, results[preset]):
            breath, sound = describe(attack)
            print(f"{attack['t']:7.2f} s {attack['note']:4} {breath}")
            print(f"           recording: {sound}")
            if model is None:
                print("           model: silent")
            else:
                print(
                    f"           model:     {describe(model)[1]}, "
                    f"starts {model['onset_vs_rec_ms']:+5.0f} ms later"
                )


if __name__ == "__main__":
    main()
