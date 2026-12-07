#!/usr/bin/env python3
"""Compare physical-model hypotheses against WAV and WARBL recordings. See docs/Recording-study.md."""

import argparse
import csv
import hashlib
import json
import re
import subprocess
from pathlib import Path

import numpy as np
from attacks import pitch
from fit_voicing import WHISTLECHECK, parse_analysis
from scipy.io import wavfile
from scipy.signal import butter, savgol_filter, sosfiltfilt

# Only settings that can be saved in an instrument. Probe-only switches need a separate render.
SETTINGS = {
    "st",
    "conv",
    "noise",
    "direct",
    "chiff",
    "gain",
    "slow",
    "stages",
    "spread",
    "jet",
    "thin",
    "cutoff",
    "lowre",
    "flat",
    "flattop",
    "bend",
    "edgesweep",
    "tap",
    "soft",
    "knock",
    "gap",
    "bodypitch",
    "bodyring",
    "mass",
    "friction",
    "windway",
    "edge",
    "wallloss",
    "vortex",
}
BANDS = ((500, 2000), (2000, 4000), (4000, 8000))
KINDS = {"ramp", "steady", "attack", "release"}
FIELDS = [
    "time_s",
    "level_dbfs",
    "pitch_hz",
    *(f"h{k}_db" for k in range(2, 9)),
    *(f"residual_{lo}_{hi}_db" for lo, hi in BANDS),
]


def read_audio(path):
    rate, raw = wavfile.read(path)
    if raw.ndim == 2:
        raw = raw[:, 0]
    if not raw.size or rate < 8000:
        raise ValueError(f"{path}: expected non-empty audio sampled at 8 kHz or higher")
    audio = raw.astype(float)
    if raw.dtype.kind == "i":
        audio /= -float(np.iinfo(raw.dtype).min)
    elif raw.dtype.kind == "u":
        midpoint = (int(np.iinfo(raw.dtype).max) + 1) / 2
        audio = (audio - midpoint) / midpoint
    if not np.all(np.isfinite(audio)):
        raise ValueError(f"{path}: WAV contains non-finite samples")
    return rate, audio


def stats(values):
    values = np.asarray(values)
    values = values[np.isfinite(values)]
    return {
        "n": len(values),
        "median": float(np.median(values)) if len(values) else None,
    }


def residual(audio, rate):
    """Remove bins around locally tracked harmonics, then overlap-add an audible residual."""
    width = round(0.04 * rate)
    hop = round(0.01 * rate)
    window = np.hanning(width)
    freqs = np.fft.rfftfreq(width, 1 / rate)
    band_masks = [(freqs >= lo) & (freqs < hi) for lo, hi in BANDS]
    weights = np.zeros(len(audio))
    remainder = np.zeros(len(audio))
    rows = []
    for start in range(0, len(audio) - width + 1, hop):
        frame = audio[start : start + width]
        level = 10 * np.log10(np.mean(frame**2) + 1e-20)
        f0, clarity = pitch(frame, rate, fmin=125, fmax=4000) if level > -75 else (0, 0)
        spectrum = np.fft.rfft(frame * window)
        harmonics = np.full(7, np.nan)
        bands = np.full(len(BANDS), np.nan)
        if clarity >= 0.65:
            # At the highest harmonics, cap the notch width to retain space for the residual.
            nearest = np.round(freqs / f0)
            tolerance = np.minimum(
                np.maximum(2 * rate / width, 0.012 * freqs), 0.2 * f0
            )
            tonal = (nearest >= 1) & (np.abs(freqs - nearest * f0) <= tolerance)
            power = np.abs(spectrum) ** 2
            fundamental = power[tonal & (nearest == 1)].sum()
            if fundamental > 1e-16:
                for k in range(2, 9):
                    if k * f0 < 0.45 * rate:
                        harmonics[k - 2] = 10 * np.log10(
                            power[tonal & (nearest == k)].sum() / fundamental + 1e-12
                        )
                for k, (mask, (_, hi)) in enumerate(zip(band_masks, BANDS)):
                    if hi <= rate / 2:
                        bands[k] = 10 * np.log10(
                            power[mask & ~tonal].sum() / fundamental + 1e-12
                        )
                spectrum[tonal] = 0
            else:
                f0 = np.nan
        else:
            f0 = np.nan
        remainder[start : start + width] += np.fft.irfft(spectrum, n=width) * window
        weights[start : start + width] += window**2
        rows.append(((start + width / 2) / rate, level, f0, *harmonics, *bands))

    valid = weights > 1e-5
    remainder[valid] /= weights[valid]
    remainder[~valid] = 0
    return np.asarray(rows), remainder


def envelope_times(audio, rate, kind):
    step = round(rate * 0.002)
    env = np.sqrt(
        np.mean(audio[: len(audio) // step * step].reshape(-1, step) ** 2, axis=1)
    )
    # It takes three consecutive frames to cross a threshold.
    plateau = float(
        np.median(env[-len(env) // 3 :] if kind == "attack" else env[: len(env) // 3])
    )
    if plateau < 10 ** (-60 / 20):
        return None
    if kind == "release":
        env = env[::-1]
    crossings = []
    for fraction in (0.1, 0.9):
        above = np.convolve(env >= fraction * plateau, np.ones(3), mode="valid")
        indices = np.flatnonzero(above == 3)
        if not len(indices):
            return None
        crossings.append((indices[0] + 0.5) * step / rate)
    t10, t90 = crossings
    if kind == "release":
        t10, t90 = len(audio) / rate - t10, len(audio) / rate - t90
    return {"t10_s": t10, "t90_s": t90, "duration_ms": abs(t90 - t10) * 1000}


def onset_residual(audio, remainder, rate, timing):
    # Compare noise at each sound's own onset to its own later tone, retaining timing as a separate metric.
    start = round(timing["t10_s"] * rate)
    stop = start + round(0.03 * rate)
    steady = audio[-len(audio) // 3 :]
    if stop > len(audio):
        return None
    band = butter(4, [2000, 4000], btype="bandpass", fs=rate, output="sos")
    onset = sosfiltfilt(band, remainder)[start:stop]
    return float(10 * np.log10(np.mean(onset**2) / np.mean(steady**2) + 1e-12))


def register_changes(trace, column, pressure, slope):
    # The provided register labels are 50 ms apart. Require two consecutive labels.
    held = 0
    previous = 0
    changes = []
    for i, row in enumerate(trace):
        if not np.isfinite(row[column]):
            continue
        current = int(row[column])
        if current and current == previous and current != held:
            t = row[0] - 0.05
            changes.append(
                {
                    "from": held,
                    "to": current,
                    "time_s": t,
                    "pressure_pa": float(np.interp(t, trace[:, 0], pressure)),
                    "pressure_rate_pa_s": float(np.interp(t, trace[:, 0], slope)),
                }
            )
            held = current
        previous = current
    return changes


def read_trace(path, spans):
    with path.open() as handle:
        method, offset, drift, start, end = (
            handle.readline().removeprefix("# ").strip().split(",")
        )
        rows = list(csv.DictReader(handle))
    sync = {
        "method": method,
        "offset_ms": float(offset),
        "drift_ppm": float(drift),
        "start_match": float(start) if method == "envelope" else None,
        "end_match": float(end) if method == "envelope" else None,
    }
    traces = [[] for _ in spans]
    for row in rows:
        traces[int(row["span"])].append(
            [
                float(row[key] or "nan")
                for key in (
                    "time_s",
                    "pressure_pa",
                    "recording_register",
                    "model_register",
                )
            ]
        )
    return sync, [np.asarray(trace) for trace in traces]


def extract(audio, rate, spans, output):
    features = []
    output.mkdir()
    for span in spans:
        start, end = (round(span[key] * rate) for key in ("start_s", "end_s"))
        clip = audio[start:end]
        frames, remainder = residual(clip, rate)
        frames[:, 0] += start / rate
        wavfile.write(
            output / f"{span['id']}-residual.wav", rate, remainder.astype(np.float32)
        )
        timing = (
            envelope_times(clip, rate, span["kind"])
            if span["kind"] in {"attack", "release"}
            else None
        )
        if timing:
            if span["kind"] == "attack" and rate > 8000:
                timing["onset_residual_2_4khz_db"] = onset_residual(
                    clip, remainder, rate, timing
                )
            timing["t10_s"] += start / rate
            timing["t90_s"] += start / rate
        features.append((frames, timing))
    return features


def upper_harmonic_energy(frames):
    """H4–H8 combined power relative to H1, for frames with all five harmonics measured."""
    db = frames[:, 5:10]
    return 10 * np.log10(np.sum(10 ** (db / 10), axis=1))


def harmonic_pressure_response(real, sim, paired, labels, pressure, rate):
    """Summarize H2–H8 against shared mouth pressure, within stable registers."""
    if len(labels) < 3:
        return []
    time = real[:, 0]
    upper_real = upper_harmonic_energy(real)
    upper_sim = upper_harmonic_energy(sim)
    upper_measured = np.isfinite(upper_real) & np.isfinite(upper_sim)
    # Require the pitch windows 100 ms before and after the frame to agree.
    before = np.searchsorted(labels[:, 0], time - 0.1, side="right") - 1
    after = np.searchsorted(labels[:, 0], time + 0.1)
    covered = (before >= 0) & (after < len(labels))
    before = before.clip(0, len(labels) - 1)
    after = after.clip(0, len(labels) - 1)
    registers = labels[:, 2:]
    # A run ID also rejects a brief excursion that returns to the same register.
    runs = np.r_[0, np.cumsum(np.any(registers[1:] != registers[:-1], axis=1))]
    left = registers[before]
    stable = (
        (runs[before] == runs[after]) & (left[:, 0] == left[:, 1]) & (left[:, 0] > 0)
    )
    # Quarter-octave pressure bins. Use paired samples so both sides cover the same actual pressure.
    log_pressure = np.log2(np.maximum(pressure, 1.0))
    bins = np.floor(4 * log_pressure).astype(int)
    out = []
    for register in np.unique(left[stable, 0]):
        same_register = (
            paired & covered & stable & (left[:, 0] == register) & (pressure > 0)
        )
        for sweep, direction in (
            ("all", np.ones(len(rate), dtype=bool)),
            ("rising", rate > 50),
            ("falling", rate < -50),
        ):
            points = []
            in_sweep = same_register & direction
            for key in np.unique(bins[in_sweep]):
                keep = in_sweep & (bins == key)
                if keep.sum() < 12:
                    continue
                upper_keep = keep & upper_measured
                points.append(
                    {
                        "pa": float(np.median(pressure[keep])),
                        "n": int(keep.sum()),
                        "upper_harmonic_energy_db": {
                            "recording": stats(upper_real[upper_keep]),
                            "model": stats(upper_sim[upper_keep]),
                        },
                        "recording_db": [
                            stats(real[keep, k])["median"] for k in range(3, 10)
                        ],
                        "model_db": [
                            stats(sim[keep, k])["median"] for k in range(3, 10)
                        ],
                    }
                )
            if len(points) < 2:
                continue
            x = np.log2([item["pa"] for item in points])
            slopes, deltas = {}, {}
            for key in ("recording_db", "model_db"):
                y = np.array([item[key] for item in points], dtype=float)
                slopes[key] = []
                for values in y.T:
                    valid = np.isfinite(values) & (values >= -65)
                    slope = None
                    if valid.sum() >= 3 and np.ptp(x[valid]) >= 0.45:
                        slope = float(np.polyfit(x[valid], values[valid], 1)[0])
                    slopes[key].append(slope)
                deltas[key] = [
                    float(b - a) if np.isfinite(a) and np.isfinite(b) else None
                    for a, b in zip(y[0], y[-1])
                ]
            upper_deltas = {}
            for side in ("recording", "model"):
                low, high = (
                    point["upper_harmonic_energy_db"][side]["median"]
                    for point in (points[0], points[-1])
                )
                upper_deltas[side] = (
                    high - low if low is not None and high is not None else None
                )
            out.append(
                {
                    "register": int(register),
                    "direction": sweep,
                    "bins": points,
                    "upper_harmonic_soft_to_strong_db": upper_deltas,
                    "soft_to_strong_db": deltas,
                    "db_per_pressure_doubling": slopes,
                }
            )
    return out


def compare(span, recording, model, trace, output):
    real, real_timing = recording
    sim, sim_timing = model
    time, pressure = trace[:, :2].T
    if not np.all(np.isfinite(pressure)):
        raise ValueError(f"{span['id']}: pressure log does not cover the span")
    slope = savgol_filter(pressure, 11, 2, deriv=1, delta=0.01)
    time_sim = sim[:, 0]
    # Both feature tracks use a 10 ms hop. Match the nearest center, even at different sample rates.
    right = np.searchsorted(time_sim, real[:, 0]).clip(1, len(sim) - 1)
    left = right - 1
    index = np.where(
        real[:, 0] - time_sim[left] < time_sim[right] - real[:, 0], left, right
    )
    sim = sim[index]
    f0_real, f0_model = real[:, 2], sim[:, 2]
    with np.errstate(divide="ignore", invalid="ignore"):
        cents = 1200 * np.log2(f0_model / f0_real)
    paired = (np.abs(sim[:, 0] - real[:, 0]) < 0.006) & (np.abs(cents) < 150)
    if span["kind"] in {"attack", "release"}:
        # Without two measured boundaries there is no matched attack/release window.
        paired &= bool(real_timing and sim_timing)
        if real_timing and sim_timing:
            lower = max(min(t["t10_s"], t["t90_s"]) for t in (real_timing, sim_timing))
            upper = min(max(t["t10_s"], t["t90_s"]) for t in (real_timing, sim_timing))
            paired &= (real[:, 0] >= lower) & (real[:, 0] <= upper)
    errors = sim[:, 3:] - real[:, 3:]
    # Ignore differences below a harmonic floor rather than rewarding fits to room noise.
    harmonic_error = np.maximum(sim[:, 3:10], -65) - np.maximum(real[:, 3:10], -65)
    labels = trace[np.isfinite(trace[:, 2]) & np.isfinite(trace[:, 3])]
    voiced = labels[labels[:, 2] > 0]
    paired_pa = np.interp(real[:, 0], time, pressure)
    relative_rate = np.interp(real[:, 0], time, slope)
    timing = {
        "recording": real_timing.copy() if real_timing else None,
        "model": sim_timing.copy() if sim_timing else None,
    }
    for side in timing.values():
        if side:
            side["pa_at_t10"] = float(np.interp(side["t10_s"], time, pressure))
    upper_real = upper_harmonic_energy(real)
    upper_sim = upper_harmonic_energy(sim)
    upper_paired = paired & np.isfinite(upper_real) & np.isfinite(upper_sim)
    with output.open("w", newline="") as handle:
        writer = csv.writer(handle)
        writer.writerow(
            [
                "pressure_pa",
                "pressure_rate_pa_s",
                "same_pitch",
                *("recording_" + key for key in FIELDS),
                *("model_" + key for key in FIELDS),
            ]
        )
        writer.writerows(zip(paired_pa, relative_rate, paired, *real.T, *sim.T))
    return {
        "id": span["id"],
        "fingering": span["fingering"],
        "kind": span["kind"],
        "same_register_fraction": float(np.mean(voiced[:, 2] == voiced[:, 3]))
        if len(voiced)
        else None,
        "recorded_register_frames": len(voiced),
        "matching_register_frames": int(np.count_nonzero(voiced[:, 2] == voiced[:, 3])),
        "paired_timbre_frames": int(paired.sum()),
        "upper_harmonic_energy_db": {
            "recording": stats(upper_real[upper_paired]),
            "model": stats(upper_sim[upper_paired]),
        },
        "harmonics_by_pressure": harmonic_pressure_response(
            real, sim, paired, labels, paired_pa, relative_rate
        )
        if span["kind"] in {"ramp", "steady"}
        else [],
        "steady_harmonics_db": {
            "recording": [stats(real[paired, k])["median"] for k in range(3, 10)],
            "model": [stats(sim[paired, k])["median"] for k in range(3, 10)],
        }
        if span["kind"] == "steady"
        else None,
        "pitch_error_cents": stats(cents[paired]),
        "harmonic_absolute_error_db": stats(np.abs(harmonic_error[paired]).flatten()),
        "spectral_error_db": {
            key: stats(errors[paired, i]) for i, key in enumerate(FIELDS[3:])
        },
        "recording_changes": register_changes(trace, 2, pressure, slope),
        "model_changes": register_changes(trace, 3, pressure, slope),
        "timing": timing,
    }


def run_check(command, log):
    completed = subprocess.run(
        command,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        check=False,
    )
    log.write_text(completed.stdout, encoding="utf-8")
    if completed.returncode:
        last_line = completed.stdout.strip().splitlines()[-1:] or [
            "No diagnostic output"
        ]
        raise ValueError(f"WhistleCheck failed ({log}): {last_line[0]}")
    return completed.stdout


def identifier(value):
    if not isinstance(value, str) or not re.fullmatch(
        r"[a-zA-Z0-9][a-zA-Z0-9_-]*", value
    ):
        raise ValueError(f"Invalid study identifier: {value!r}")
    return value


def input_file(root, name):
    path = (root / name).resolve()
    if not path.is_file():
        raise ValueError(f"Missing input: {path}")
    return path


def variant_options(variant):
    overrides = variant.get("overrides", {})
    for key, value in overrides.items():
        if (
            key not in SETTINGS
            or not isinstance(value, (int, float))
            or not np.isfinite(value)
        ):
            raise ValueError(
                f"Expected a saved voicing setting and finite number: {key}={value}"
            )
        if key in {"jet", "stages"} and value != int(value):
            raise ValueError(f"{key} requires an integer")
    return [f"{key}={value:.12g}" for key, value in overrides.items()]


def read_spans(take, duration):
    spans = take["spans"]
    used = set()
    end = 0.0
    for span in spans:
        name = identifier(span["id"])
        start, stop = span["start_s"], span["end_s"]
        if name in used or not (end <= start <= stop - 0.25 and stop <= duration):
            raise ValueError(
                f"{name}: require unique IDs and ordered, non-overlapping spans of at least 0.25 s inside the WAV"
            )
        if not re.fullmatch(r"[xohp-]+|[A-G]#?[0-9]", span["fingering"]):
            raise ValueError(f"{name}: expected a chart pattern or low-register note")
        if span["kind"] not in {"ramp", "steady", "attack", "release"}:
            raise ValueError(f"{name}: unknown span kind")
        used.add(name)
        end = stop
    if not spans:
        raise ValueError("A pressure take needs at least one annotated span")
    return spans


def plot_span(output, span, trace, recordings, model, changes):
    from matplotlib.figure import Figure

    real, _ = recordings
    sim, _ = model
    fig = Figure(figsize=(10, 8), layout="constrained")
    time, pressure = trace[:, :2].T
    ax_pressure, ax_pitch, ax_noise = fig.subplots(3, 1, sharex=True)
    ax_pressure.plot(time, pressure, color="0.35", label="Measured pressure")
    ax_pressure.set_ylabel("Pressure (Pa)")
    for ax, data_a, data_b, label in [
        (ax_pitch, real[:, 2], sim[:, 2], "Tracked pitch (Hz)"),
        (ax_noise, real[:, -2], sim[:, -2], "2–4 kHz residual (dB re H1)"),
    ]:
        ax.plot(real[:, 0], data_a, label="Recording")
        ax.plot(sim[:, 0], data_b, label="Model", alpha=0.8)
        ax.set_ylabel(label)
        ax.legend(loc="best")
    for color, key in [("C0", "recording_changes"), ("C1", "model_changes")]:
        for event in changes[key]:
            if event["from"]:
                ax_pressure.axvline(event["time_s"], color=color, alpha=0.7)
    ax_noise.set_xlabel("Recording time (s)")
    fig.suptitle(f"{span['id']}  ·  {span['fingering']}")
    fig.savefig(output, dpi=120)


def plot_harmonic_pressure(output, title, response):
    from matplotlib.figure import Figure

    rows = [entry for entry in response if entry["direction"] == "all"]
    if not rows:
        return
    fig = Figure(figsize=(13, 2.8 * len(rows)), layout="constrained")
    axes = fig.subplots(len(rows), 7, squeeze=False)
    for row, entry in zip(axes, rows):
        bins = entry["bins"]
        for harmonic, ax in enumerate(row):
            for key, label in (("recording_db", "Recording"), ("model_db", "Model")):
                ax.plot(
                    [point["pa"] for point in bins],
                    [point[key][harmonic] for point in bins],
                    marker=".",
                    label=label,
                )
            ax.set_xscale("log", base=2)
            ax.set_title(f"H{harmonic + 2}")
            if harmonic == 0:
                ax.set_ylabel(f"Register {entry['register']}\ndB relative to H1")
    axes[0, 0].legend(fontsize=8, loc="best")
    fig.supxlabel("Mouth pressure (Pa)")
    fig.suptitle(title)
    fig.savefig(output, dpi=120)


def plot_registers(output, results):
    from matplotlib.figure import Figure

    ramps = [result for result in results if result["kind"] == "ramp"]
    columns = min(2, len(ramps))
    rows = (len(ramps) + columns - 1) // columns
    fig = Figure(figsize=(10, 3.2 * rows), layout="constrained")
    axes = fig.subplots(rows, columns, squeeze=False).flatten()
    for ax, result in zip(axes, ramps):
        for marker, side in [("o", "recording"), ("x", "model")]:
            events = [event for event in result[side + "_changes"] if event["from"]]
            x = [event["pressure_rate_pa_s"] for event in events]
            y = [event["pressure_pa"] for event in events]
            ax.scatter(x, y, marker=marker, label=side.capitalize())
            for event in events:
                ax.annotate(
                    f"{event['from']}→{event['to']}",
                    (event["pressure_rate_pa_s"], event["pressure_pa"]),
                    xytext=(3, 5 if side == "recording" else -9),
                    textcoords="offset points",
                    fontsize=7,
                )
        ax.axvline(0, color="0.8")
        ax.set_title(result["id"])
    for ax in axes[len(ramps) :]:
        ax.set_visible(False)
    axes[0].legend(loc="best")
    fig.supxlabel("Local pressure rate (Pa/s)")
    fig.supylabel("Pressure at detected register change (Pa)")
    fig.savefig(output, dpi=120)


def identity(path):
    with path.open("rb") as handle:
        return {
            "path": str(path),
            "sha256": hashlib.file_digest(handle, "sha256").hexdigest(),
        }


def study(manifest, output, binary, plots):
    config = json.loads(manifest.read_text(encoding="utf-8"))
    root = manifest.parent
    binary = binary.resolve()
    variants = config["variants"]
    takes = config["takes"]
    if not variants or not takes:
        raise ValueError("Provide at least one variant and one take")
    for entries in (variants, takes):
        names = [identifier(item["id"]) for item in entries]
        if len(set(names)) != len(names):
            raise ValueError(f"Duplicate identifiers: {names}")
    for variant in variants:
        variant_options(variant)
        if variant["preset"].lower().endswith(".whistle"):
            variant["preset"] = str(input_file(root, variant["preset"]))
        variant["binary"] = str(
            input_file(root, variant.get("whistlecheck", str(binary)))
        )

    output.mkdir()
    report = {
        "manifest": identity(manifest),
        "binaries": {
            path: identity(Path(path)) for path in {v["binary"] for v in variants}
        },
        "takes": {},
    }
    exported = set()
    for take in takes:
        wav = input_file(root, take["wav"])
        rate, audio = read_audio(wav)
        directory = output / take["id"]
        directory.mkdir()
        peak = float(np.max(np.abs(audio)))
        result = {
            "role": take.get("role", "comparison"),
            "source": identity(wav),
            "audio_peak": peak,
            "fraction_at_full_scale": float(np.mean(np.abs(audio) >= 0.99999)),
            "variants": {},
        }
        report["takes"][take["id"]] = result
        if "pressure" in take:
            pressure = input_file(root, take["pressure"])
            spans = read_spans(take, len(audio) / rate)
            result.update(
                pressure_source=identity(pressure),
                annotations=spans,
                breath_ms=take.get("breath_ms", 0),
                zero_counts=take.get("zero_counts"),
            )
            actual = extract(audio, rate, spans, directory / "recording")
            follow = ",".join(
                f"{span['fingering']}@{span['start_s']}-{span['end_s']}"
                for span in spans
            )
        elif "spans" in take:
            raise ValueError(f"{take['id']}: annotated playback needs a pressure log")
        for variant in variants:
            name = variant["id"]
            run = directory / name
            run.mkdir()
            options = variant_options(variant)
            preset, renderer = variant["preset"], variant["binary"]
            comparison = {
                "preset": identity(Path(preset))
                if preset.lower().endswith(".whistle")
                else preset,
                "binary": renderer,
                "overrides": variant.get("overrides", {}),
                "hypothesis": variant.get("hypothesis"),
            }
            result["variants"][name] = comparison
            if "pressure" not in take:
                log = run_check(
                    [
                        renderer,
                        "analyse",
                        wav,
                        preset,
                        f"wav={run / 'model'}",
                        "floatwav=1",
                        *options,
                    ],
                    run / "whistlecheck.txt",
                )
                tables = parse_analysis(log)
                if len(tables) != 2 or not all(tables):
                    raise ValueError(
                        f"{take['id']}: could not read recording and model note tables"
                    )
                comparison["scale_notes"] = dict(zip(("recording", "model"), tables))
                continue

            trace_path = run / "controls.csv"
            command = [
                renderer,
                "swell",
                wav,
                preset,
                f"pressure={pressure}",
                f"follow={follow}",
                f"tracecsv={trace_path}",
                f"wav={run / 'model'}",
                "floatwav=1",
                f"breath={take.get('breath_ms', 0)}",
                *options,
            ]
            if "sync" in take:
                sync = take["sync"]
                offset, drift = sync["offset_ms"], sync["drift_ppm"]
                if not all(np.isfinite([offset, drift])) or drift <= -1e6:
                    raise ValueError(f"{take['id']}: invalid manual clock mapping")
                command.append(f"sync={offset},{drift}")
            if "zero_counts" in take:
                command.append(f"zero={take['zero_counts']}")
            if name not in exported:
                candidate = output / f"{name}.whistle"
                command.append(f"candidate={candidate}")

            run_check(command, run / "whistlecheck.txt")
            comparison["candidate"] = f"{name}.whistle"
            exported.add(name)
            sync, traces = read_trace(trace_path, spans)
            comparison["sync"] = sync
            model_rate, model_audio = read_audio(run / "model-follow.wav")
            comparison["model_audio_peak"] = float(np.max(np.abs(model_audio)))
            simulated = extract(model_audio, model_rate, spans, run / "residual")
            results = []
            for span, rec, sim, trace in zip(spans, actual, simulated, traces):
                measures = compare(span, rec, sim, trace, run / f"{span['id']}.csv")
                results.append(measures)
                if plots:
                    plot_span(
                        run / f"{span['id']}.png", span, trace, rec, sim, measures
                    )
                    plot_harmonic_pressure(
                        run / f"{span['id']}-harmonics.png",
                        span["id"],
                        measures["harmonics_by_pressure"],
                    )
            if plots and any(m["kind"] == "ramp" for m in results):
                plot_registers(run / "register-changes.png", results)
            comparison["spans"] = results

    path = output / "report.json"
    path.write_text(
        json.dumps(report, indent=2, allow_nan=False) + "\n", encoding="utf-8"
    )
    return path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("output", type=Path, help="new directory for the study results")
    parser.add_argument("--whistlecheck", type=Path, default=Path(WHISTLECHECK))
    parser.add_argument(
        "--plots",
        action="store_true",
        help="write PNG comparisons (requires matplotlib)",
    )
    args = parser.parse_args()
    try:
        if args.plots:
            import matplotlib

            matplotlib.use("Agg")
        report = study(
            args.manifest.resolve(),
            args.output.resolve(),
            args.whistlecheck,
            args.plots,
        )
    except (OSError, ValueError, KeyError, TypeError, ImportError) as error:
        parser.exit(1, f"recording study: {error}\n")
    print(report)


if __name__ == "__main__":
    main()
