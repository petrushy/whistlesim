"""Summary of attack_compare.py's results: per attack, then medians by kind.

Usage: attack_summary.py <prefix>.pkl

An attack is "soft" when the breath took more than 40 ms to rise (untongued), "sharp" otherwise.
Needs numpy.
"""

import pickle
import sys

import numpy as np

FIRST_OCTAVE_BELOW_HZ = 1150  # Above this a high D whistle's note is in its second octave
SOFT_BREATH_RISE_MS = 40


def is_soft(attack):
    return attack.get("breath_rise_ms", 0) > SOFT_BREATH_RISE_MS


def median(values):
    finite = [value for value in values if value is not None and np.isfinite(value)]
    return np.median(finite) if finite else np.nan


def register_changes(models):
    """How many attacks start in a register above, and below, the one they settle in."""
    up = down = 0
    for model in models:
        if model["chirp"] < 15 or not model["chirp_to"]:
            continue
        settled_octave, start_octave = model["note"][-1], model["chirp_to"][-1]
        if start_octave > settled_octave:
            up += 1
        elif start_octave < settled_octave:
            down += 1
    return up, down


def print_per_attack(recorded, results):
    print("Per attack (s = soft breath onset, h = sharp or tongued):")
    for i, attack in enumerate(recorded):
        kind = "s" if is_soft(attack) else "h"
        print(
            f"{attack['t']:6.1f} s {attack['note']:4} {kind} "
            f"breath {attack.get('pa', np.nan):5.0f} Pa x{attack.get('breath_peak', np.nan):3.1f}"
        )
        print(
            f"      recording: rise {attack['rise_ms']:4.0f} ms, "
            f"overshoot {attack['overshoot_db']:+5.1f} dB, "
            f"other register {attack['chirp']:3d} ms {attack['chirp_to']:>4}, "
            f"chiff {attack['chiff']:5.0f} dB"
        )
        for preset, models in results.items():
            model = models[i]
            if model is None:
                print(f"      {preset[:30]:30}: silent")
                continue
            print(
                f"      {preset[:30]:30}: rise {model['rise_ms']:4.0f} ms, "
                f"overshoot {model['overshoot_db']:+5.1f} dB, "
                f"other register {model['chirp']:3d} ms {model['chirp_to']:>4}, "
                f"chiff {model['chiff']:5.0f} dB, "
                f"starts {model['onset_vs_rec_ms']:+4.0f} ms later"
            )


def print_groups(recorded, results):
    groups = {
        "first octave, soft": lambda a: a["f0"] < FIRST_OCTAVE_BELOW_HZ and is_soft(a),
        "first octave, sharp": lambda a: a["f0"] < FIRST_OCTAVE_BELOW_HZ and not is_soft(a),
        "second octave, sharp": lambda a: a["f0"] >= FIRST_OCTAVE_BELOW_HZ and not is_soft(a),
    }
    for label, belongs in groups.items():
        members = [i for i, attack in enumerate(recorded) if belongs(attack)]
        attacks = [recorded[i] for i in members]
        print(f"\n{label} ({len(attacks)}), medians:")
        print(
            f"  recording: rise {median([a['rise_ms'] for a in attacks]):4.0f} ms, "
            f"overshoot {median([a['overshoot_db'] for a in attacks]):+4.1f} dB, "
            f"settled {median([a['settle_ms'] for a in attacks]):4.0f} ms, "
            f"other register {sum(a['chirp'] >= 15 for a in attacks)} of {len(attacks)}, "
            f"chiff {median([a['chiff'] for a in attacks]):5.1f} dB, "
            f"sound {median([a['breath_lead_ms'] for a in attacks]):+4.0f} ms after the breath "
            f"starts, at {median([a['pa_at_sound'] for a in attacks]):4.0f} Pa, "
            f"breath peak x{median([a['breath_peak'] for a in attacks]):.1f}"
        )
        for preset, models in results.items():
            measured = [models[i] for i in members if models[i] is not None]
            # The model's start, counted from the recording's breath start.
            leads = [
                models[i]["onset_vs_rec_ms"] + recorded[i]["breath_lead_ms"]
                for i in members
                if models[i] is not None
            ]
            up, down = register_changes(measured)
            print(
                f"  {preset[:38]:38}: rise {median([m['rise_ms'] for m in measured]):4.0f} ms, "
                f"overshoot {median([m['overshoot_db'] for m in measured]):+4.1f} dB, "
                f"settled {median([m['settle_ms'] for m in measured]):4.0f} ms, "
                f"starts above {up}, below {down}, "
                f"chiff {median([m['chiff'] for m in measured]):5.1f} dB, "
                f"sound {median(leads):+4.0f} ms after the breath starts, "
                f"at {median([m['pa_at_sound'] for m in measured]):4.0f} Pa"
            )


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return
    with open(sys.argv[1], "rb") as file:
        recorded, results = pickle.load(file)
    print_per_attack(recorded, results)
    print_groups(recorded, results)


if __name__ == "__main__":
    main()
