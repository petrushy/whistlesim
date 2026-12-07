#!/usr/bin/env python3
"""Scale a .whistle instrument to another key, then retune it to the played pitch.

    tools/scale_whistle.py <source.whistle> <note> [<note> ...] [--out <dir>] [--name "<base name>"]

<note> is the new lowest note, e.g. B4, A4, G4, F4, D4 (Bb4 and A#4 both work). Each result is
written as "<base name> in <note>.whistle" in --out (default: the source's folder) and named
"<base name>, <note>" inside.

How it scales (see Presets/README.md, "Scaling a whistle to another key"):
  - Every length is multiplied by r = f_source / f_new: the bore (length, diameters, wall, head
    section), the holes (positions and diameters) and the fipple (windway height and length, window
    length and width, edge offset). The whole instrument grows alike, so f*h/U (the jet's Strouhal
    number) is the same at the same blowing pressure: each note speaks at the same breath, and the
    voicing and a learned breath carry over unchanged.
  - The body's knock resonance is divided by r (a bigger body rings lower).
  - The tuning goal stays, with its lowestNote set to the new note.
  - Losses and the window's end correction don't scale exactly, so it is then retuned with
    `WhistleCheck playtune <file> lowest=<Hz>` (bore length, head section and holes), and those
    values are written back into the file.
"""

import argparse
import json
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
WHISTLECHECK = os.path.join(
    HERE, "..", "build", "WhistleCheck_artefacts", "Release", "WhistleCheck"
)
NAMES = {
    "C": 0,
    "C#": 1,
    "DB": 1,
    "D": 2,
    "D#": 3,
    "EB": 3,
    "E": 4,
    "F": 5,
    "F#": 6,
    "GB": 6,
    "G": 7,
    "G#": 8,
    "AB": 8,
    "A": 9,
    "A#": 10,
    "BB": 10,
    "B": 11,
}


def note_hz(note, reference_a):
    m = re.fullmatch(r"([A-Ga-g][#b]?)(-?\d+)", note)
    if not m or m[1].upper() not in NAMES:
        sys.exit(f"Not a note: {note} (e.g. B4, Bb4, F#4)")
    midi = (int(m[2]) + 1) * 12 + NAMES[m[1].upper()]
    return reference_a * 2.0 ** ((midi - 69) / 12.0)


def source_lowest_hz(d):
    """The source's lowest note in Hz (as presetLowestNote in WhistleGeometry.cpp)."""
    ref = d.get("referenceA_Hz", 440.0)
    if "lowestNote" in d.get("tuning", {}):
        return note_hz(d["tuning"]["lowestNote"], ref)
    if d.get("fingeringChart") == "baroqueRecorder":
        at440 = 523.25
    else:
        at440 = 293.66 if d["bore"]["length_mm"] > 400.0 else 587.33
    return at440 * 2.0 ** (d.get("chartTranspose", 0) / 12.0) * ref / 440.0


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument("source")
    parser.add_argument("notes", nargs="+")
    parser.add_argument("--out")
    parser.add_argument("--name")
    parser.add_argument("--whistlecheck", default=WHISTLECHECK)
    args = parser.parse_args()

    with open(args.source, encoding="utf-8") as f:
        base = json.load(f)
    out_dir = args.out or os.path.dirname(os.path.abspath(args.source))
    base_name = args.name or base["name"]
    from_hz = source_lowest_hz(base)

    for note in args.notes:
        hz = note_hz(note, base.get("referenceA_Hz", 440.0))
        r = from_hz / hz
        d = json.loads(json.dumps(base))
        d["name"] = f"{base_name}, {note}"
        bore = d["bore"]
        for key in (
            "length_mm",
            "diameterTop_mm",
            "diameterFoot_mm",
            "wallThickness_mm",
            "headLength_mm",
            "headDiameter_mm",
            "headStraightLength_mm",
        ):
            if key in bore:
                bore[key] *= r
        for hole in d["holes"]:
            hole["position_mm"] *= r
            hole["diameter_mm"] *= r
        for key in d["fipple"]:
            d["fipple"][key] *= r
        if "bodyPitch_Hz" in d.get("voicing", {}):
            d["voicing"]["bodyPitch_Hz"] /= r
        d.setdefault("tuning", {})["lowestNote"] = note

        path = os.path.join(out_dir, f"{base_name} in {note}.whistle")
        with open(path, "w", encoding="utf-8") as f:
            json.dump(d, f, indent=2, ensure_ascii=False)
        print(f"{note}: {hz:.2f} Hz, scaled x{r:.4f} -> {path}")

        result = subprocess.run(
            [args.whistlecheck, "playtune", path, f"lowest={hz}"],
            capture_output=True,
            text=True,
            check=False,
        )
        print(result.stdout)
        m = re.search(
            r"code: length ([\d.]+), head ([\d.]+) long, ([\d.]+) diameter at the window, "
            r"straight ([\d.]+)\s*"
            r"\{ \{(.*)\} \}",
            result.stdout,
        )
        if not m:
            print(f"{note}: the tuner didn't converge; left as scaled, not retuned")
            continue
        # WhistleCheck prints metres; the file is in mm.
        (
            bore["length_mm"],
            bore["headLength_mm"],
            bore["headDiameter_mm"],
            bore["headStraightLength_mm"],
        ) = (float(m[i]) * 1000.0 for i in range(1, 5))
        holes = [
            (float(p), float(dia))
            for on, p, dia in re.findall(r"\{ (true|false), ([\d.]+), ([\d.]+) \}", m[5])
            if on == "true"
        ]
        if len(holes) != len(d["holes"]):
            sys.exit(
                f"{note}: expected {len(d['holes'])} holes from WhistleCheck, got {len(holes)}"
            )
        for hole, (p, dia) in zip(
            d["holes"], holes, strict=True
        ):  # Both in sensor order, enabled holes only
            hole["position_mm"], hole["diameter_mm"] = p * 1000.0, dia * 1000.0
        for hole in d["holes"]:
            hole["position_mm"], hole["diameter_mm"] = (
                round(hole["position_mm"], 3),
                round(hole["diameter_mm"], 3),
            )
        for key in bore:
            if isinstance(bore[key], float):
                bore[key] = round(bore[key], 3)
        for key in d["fipple"]:
            d["fipple"][key] = round(d["fipple"][key], 3)
        with open(path, "w", encoding="utf-8") as f:
            json.dump(d, f, indent=2, ensure_ascii=False)


if __name__ == "__main__":
    main()
