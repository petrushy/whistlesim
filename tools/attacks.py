"""Attack analysis of a recorded whistle take with its WARBL breath log.

Usage: attacks.py <recording.wav> <warbl.csv>

Finds every note's start (attack) in the recording, lines the WARBL breath log up with the sound,
and measures each attack: how fast the sound rises, whether it overshoots, how long the pitch
takes to settle, whether it starts in another register, the noise burst at the start (chiff),
and the breath itself (how fast it rose, its peak, the pressure where the note began).

The functions are also used by attack_compare.py, stability.py and partials.py.
Needs numpy and scipy.
"""

import re
import sys

import numpy as np
from scipy import signal
from scipy.io import wavfile

DEFAULT_PASCAL_PER_COUNT = 0.415148
NOTE_NAMES = ["C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"]


def load_wav(path):
    """Return (sample rate, mono float samples in -1..1)."""
    rate, samples = wavfile.read(path)
    samples = samples.astype(np.float64)
    if samples.ndim > 1:
        samples = samples[:, 0]
    peak = np.abs(samples).max()
    if peak > 2:  # Integer samples: scale 24-bit (or 32-bit) to -1..1
        samples /= 2**31 if peak > 2**24 else 2**23
    return rate, samples


def load_csv(path):
    """Return (WARBL clock in ms, mouth pressure in Pa) from a WhistleSim recording .csv.

    The zero is the reading the sensor rests at most often (not blown).
    """
    pascal_per_count = DEFAULT_PASCAL_PER_COUNT
    times, counts = [], []
    header = None
    time_column = pressure_column = -1
    with open(path) as file:
        for line in file:
            if line.startswith("#"):
                found = re.search(r"pascal_per_count\s+([\d.]+)", line)
                if found:
                    pascal_per_count = float(found.group(1))
                continue
            cells = line.strip().split(",")
            if header is None:
                header = cells
                time_column = header.index("device_ms")
                pressure_column = header.index("pressure14")
                continue
            if len(cells) <= pressure_column:
                continue
            times.append(float(cells[time_column]))
            counts.append(int(cells[pressure_column]))
    times = np.array(times)
    counts = np.array(counts)
    values, occurrences = np.unique(counts, return_counts=True)
    resting = values[occurrences.argmax()]
    return times, (counts - resting) * pascal_per_count


def envelope(samples, rate, hop_seconds):
    """RMS level in consecutive windows of hop_seconds."""
    hop = int(rate * hop_seconds)
    count = len(samples) // hop
    frames = samples[: count * hop].reshape(count, hop)
    return np.sqrt(np.mean(frames**2, axis=1) + 1e-20)


def align(samples, rate, pressure_ms, pressure_pa):
    """Line the breath log up with the sound, as WhistleCheck does.

    The sound's envelope and the pressure are compared on a 10 ms grid; the best lag is found
    near the start and near the end (the two clocks drift apart a little). Returns
    (offset, slope, match at start, match at end), with WARBL ms = offset + slope * audio ms.
    """
    sound = envelope(samples, rate, 0.01)
    first_ms = pressure_ms[0]
    grid = np.zeros(int((pressure_ms[-1] - first_ms) / 10) + 1)
    filled = np.zeros_like(grid)
    cells = ((pressure_ms - first_ms) / 10).astype(int)
    np.add.at(grid, cells, np.maximum(pressure_pa, 0))
    np.add.at(filled, cells, 1)
    grid = np.where(filled > 0, grid / np.maximum(filled, 1), 0)

    def best_lag(start, end):
        window = sound[start:end]
        best, best_match = 0, -1.0
        for lag in range(-len(sound), len(grid)):
            first = start + lag
            low, high = max(0, -first), min(len(window), len(grid) - first)
            if high - low < len(window) * 9 // 10:
                continue  # 90 % of the window must lie within the log
            part = window[low:high]
            breath = grid[first + low : first + high]
            match = np.dot(part, breath) / (np.linalg.norm(part) * np.linalg.norm(breath) + 1e-20)
            if match > best_match:
                best, best_match = lag, match
        return best, best_match

    width = min(len(sound), 2000)  # 20 s
    lag_start, match_start = best_lag(0, width)
    lag_end, match_end = best_lag(len(sound) - width, len(sound))
    middle_start, middle_end = width / 2, len(sound) - width / 2
    slope = 1 + (lag_end - lag_start) / max(1, middle_end - middle_start)
    offset = first_ms + 10 * (lag_start - (slope - 1) * middle_start)
    return offset, slope, match_start, match_end


def pitch(segment, rate, lowest_hz=500, highest_hz=2400):
    """Autocorrelation pitch with parabolic refinement. Returns (Hz, clarity 0..1)."""
    segment = segment - segment.mean()
    if len(segment) < rate / lowest_hz * 3:
        return 0.0, 0.0
    correlation = signal.fftconvolve(segment, segment[::-1], mode="full")[len(segment) - 1 :]
    correlation /= correlation[0] + 1e-20
    shortest, longest = int(rate / highest_hz), int(rate / lowest_hz)
    lag = shortest + np.argmax(correlation[shortest:longest])
    # The shortest lag within 0.9 of the best peak: avoids reading a note an octave low.
    peaks = [
        i
        for i in range(shortest + 1, longest - 1)
        if correlation[i] > correlation[i - 1]
        and correlation[i] >= correlation[i + 1]
        and correlation[i] > 0.9 * correlation[lag]
    ]
    if peaks:
        lag = peaks[0]
    shift = 0.0
    if 1 <= lag < len(correlation) - 1:
        before, at, after = correlation[lag - 1], correlation[lag], correlation[lag + 1]
        curvature = before - 2 * at + after
        if curvature != 0:
            shift = 0.5 * (before - after) / curvature
    return rate / (lag + shift), correlation[lag]


def name(hz):
    """Note name and its offset in cents from equal temperament (A = 440 Hz)."""
    midi = 69 + 12 * np.log2(hz / 440)
    nearest = round(midi)
    return f"{NOTE_NAMES[nearest % 12]}{nearest // 12 - 1}", (midi - nearest) * 100


def harmonics(segment, rate, fundamental, count=6):
    """Harmonics 2..count relative to the fundamental (dB)."""
    spectrum = np.abs(np.fft.rfft(segment * np.hanning(len(segment))))
    frequencies = np.fft.rfftfreq(len(segment), 1 / rate)
    levels = []
    for k in range(1, count + 1):
        band = (frequencies > k * fundamental * 0.97) & (frequencies < k * fundamental * 1.03)
        levels.append(spectrum[band].max() if band.any() else 1e-12)
    levels = np.array(levels)
    return 20 * np.log10(levels[1:] / (levels[0] + 1e-20) + 1e-12)


def noise_between_harmonics(segment, rate, fundamental):
    """Noise at 2-8 kHz between the harmonics, relative to the fundamental (dB): chiff, breath."""
    power = np.abs(np.fft.rfft(segment * np.hanning(len(segment)))) ** 2
    frequencies = np.fft.rfftfreq(len(segment), 1 / rate)
    to_harmonic = (
        np.abs(frequencies / fundamental - np.round(frequencies / fundamental)) * fundamental
    )
    between = (
        (frequencies > 2000) & (frequencies < 8000) & (to_harmonic > max(60.0, 0.25 * fundamental))
    )
    if not between.any():
        return np.nan
    bin_width = frequencies[1] - frequencies[0]
    fundamental_power = power[
        (frequencies > fundamental * 0.95) & (frequencies < fundamental * 1.05)
    ].sum()
    noise = np.median(power[between]) * (fundamental / bin_width)  # Over one harmonic spacing
    return 10 * np.log10(noise / (fundamental_power + 1e-30) + 1e-30)


# The earlier name, kept for scripts that use it.
hf_noise = noise_between_harmonics


def find_events(samples, rate, shortest_gap=0.15, shortest_note=0.25):
    """Notes as (start, end) seconds: stretches within 40 dB of the loudest, short gaps bridged."""
    hop = 0.005
    level = 20 * np.log10(envelope(samples, rate, hop))
    loudest = np.percentile(level, 99)
    sounding = level > loudest - 40
    events = []
    i, count = 0, len(sounding)
    while i < count:
        if not sounding[i]:
            i += 1
            continue
        j, gap = i, 0
        while j < count and (sounding[j] or gap < int(shortest_gap / hop)):
            gap = 0 if sounding[j] else gap + 1
            j += 1
        j -= gap
        if (j - i) * hop >= shortest_note:
            events.append((i * hop, j * hop))
        i = j + 1
    return events, level, loudest


def measure(samples, rate, start, end, pressure_at=None, known_fundamental=None):
    """Measure one attack that starts near `start` (s) and lasts to `end`.

    pressure_at(t) gives the measured breath (Pa) at a time in the recording; without it, the
    breath measures are left out (as for a model rendering, whose breath is the recording's).
    """
    result = {}
    hop = 0.002
    clip = samples[int(start * rate) - int(0.05 * rate) : int(min(end, start + 1.0) * rate)]
    level = envelope(clip, rate, hop)
    times = -0.05 + np.arange(len(level)) * hop

    # The steady part: 300-600 ms after the start (or the middle of a short note).
    steady_from = start + min(0.3, (end - start) * 0.4)
    steady_to = start + min(0.6, (end - start) * 0.8)
    steady = samples[int(steady_from * rate) : int(steady_to * rate)]
    steady_rms = np.sqrt(np.mean(steady**2))
    fundamental, _ = pitch(steady[: int(0.1 * rate)], rate)
    if known_fundamental:
        fundamental = known_fundamental
    result["f0"] = fundamental
    result["level"] = 20 * np.log10(steady_rms + 1e-20)

    def time_to_reach(share):  # When the level first reaches this share of the steady level
        index = np.argmax(level >= share * steady_rms)
        return times[index] if level[index] >= share * steady_rms else np.nan

    result["t10"] = time_to_reach(0.1)
    result["t90"] = time_to_reach(0.9)
    result["rise_ms"] = (result["t90"] - result["t10"]) * 1000
    first_200_ms = level[(times >= 0) & (times < 0.2)]
    result["overshoot_db"] = (
        20 * np.log10(first_200_ms.max() / steady_rms) if len(first_200_ms) else np.nan
    )

    # Pitch every 5 ms (20 ms windows) over the first 300 ms from the 10 % point.
    sound_start = start + (result["t10"] if np.isfinite(result["t10"]) else 0)
    track = []
    for k in range(60):
        at = sound_start + k * 0.005
        hz, clarity = pitch(samples[int(at * rate) : int((at + 0.02) * rate)], rate)
        track.append((k * 5, hz, clarity))
    result["note"], result["cents"] = name(fundamental) if fundamental > 0 else ("?", 0)

    # Cents from the steady pitch, where the pitch is clear.
    deviations = [
        (ms, 1200 * np.log2(hz / fundamental) if hz > 0 and clarity > 0.7 else np.nan)
        for ms, hz, clarity in track
    ]
    # Settled: from when the pitch stays within 15 c of the steady pitch for 100 ms.
    result["settle_ms"] = np.nan
    for i in range(len(deviations)):
        following = [cents for _, cents in deviations[i : i + 20]]
        if all(np.isfinite(cents) and abs(cents) < 15 for cents in following):
            result["settle_ms"] = deviations[i][0]
            break
    early = [cents for _, cents in deviations[:8] if np.isfinite(cents)]
    result["early_cents"] = float(np.median(early)) if early else np.nan

    # A start in another register: frames over the first 150 ms more than 500 c away.
    other = [cents for _, cents in deviations[:30] if np.isfinite(cents) and abs(cents) > 500]
    result["chirp"] = len(other) * 5  # ms
    result["chirp_to"] = name(fundamental * 2 ** (np.median(other) / 1200))[0] if other else ""

    early_part = samples[int((sound_start + 0.02) * rate) : int((sound_start + 0.06) * rate)]
    result["h_early"] = (
        harmonics(early_part, rate, fundamental) if len(early_part) > 100 else np.full(5, np.nan)
    )
    result["h_steady"] = harmonics(steady, rate, fundamental)
    first_30_ms = samples[int(sound_start * rate) : int((sound_start + 0.03) * rate)]
    result["chiff"] = noise_between_harmonics(first_30_ms, rate, fundamental)
    result["noise_steady"] = noise_between_harmonics(steady, rate, fundamental)

    if pressure_at is not None:
        add_breath_measures(result, pressure_at, start, steady_from, steady_to)
    return result


def add_breath_measures(result, pressure_at, start, steady_from, steady_to):
    """The breath around an attack: its steady level, how fast it rose, its peak."""
    times = np.arange(start - 0.4, start + 0.4, 0.002)
    breath = np.array([pressure_at(t) for t in times])
    steady = np.nanmedian([pressure_at(t) for t in np.arange(steady_from, steady_to, 0.01)])
    result["pa"] = steady
    # The breath starts where it was last below 10 % of its steady level before the sound.
    below = np.where((times < start + 0.05) & (breath < 0.1 * steady))[0]
    breath_start = times[below[-1]] if len(below) else np.nan
    above = []
    if np.isfinite(breath_start):
        above = np.where((times > breath_start) & (breath >= 0.9 * steady))[0]
    breath_up = times[above[0]] if len(above) else np.nan
    result["breath_rise_ms"] = (breath_up - breath_start) * 1000
    sound_at = start + result["t10"] if np.isfinite(result["t10"]) else np.nan
    result["breath_lead_ms"] = (sound_at - breath_start) * 1000  # Breath start to 10 % sound
    result["pa_at_sound"] = pressure_at(sound_at) if np.isfinite(sound_at) else np.nan
    if np.isfinite(breath_start):
        around_peak = breath[(times > breath_start) & (times < start + 0.2)]
    else:
        around_peak = breath
    result["breath_peak"] = (
        around_peak.max() / steady if len(around_peak) and steady > 0 else np.nan
    )


def nearest_pressure(pressure_ms, pressure_pa, offset, slope):
    """pressure_at(t): the breath log's nearest frame to a time in the recording (no smoothing)."""

    def pressure_at(seconds):
        ms = offset + slope * seconds * 1000
        i = np.searchsorted(pressure_ms, ms)
        low, high = max(0, i - 1), min(len(pressure_ms) - 1, i)
        nearer = low if abs(pressure_ms[low] - ms) < abs(pressure_ms[high] - ms) else high
        return pressure_pa[nearer]

    return pressure_at


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return
    rate, samples = load_wav(sys.argv[1])
    pressure_ms, pressure_pa = load_csv(sys.argv[2])
    offset, slope, match_start, match_end = align(samples, rate, pressure_ms, pressure_pa)
    print(
        f"# aligned: match {match_start:.2f} at the start, {match_end:.2f} at the end, "
        f"clocks {(slope - 1) * 1e6:+.0f} ppm"
    )
    pressure_at = nearest_pressure(pressure_ms, pressure_pa, offset, slope)
    events, _, _ = find_events(samples, rate)
    for start, end in events:
        attack = measure(samples, rate, start, end, pressure_at)
        print(
            f"{start:7.2f} s {end - start:5.2f} s  {attack['note']:4} {attack['cents']:+4.0f} c  "
            f"breath {attack['pa']:5.0f} Pa, rise {attack['breath_rise_ms']:4.0f} ms, "
            f"peak x{attack['breath_peak']:4.2f} | sound rise {attack['rise_ms']:4.0f} ms, "
            f"overshoot {attack['overshoot_db']:+4.1f} dB, settled {attack['settle_ms']:4.0f} ms, "
            f"other register {attack['chirp']:3d} ms {attack['chirp_to']:>4}, "
            f"chiff {attack['chiff']:5.1f} dB"
        )


if __name__ == "__main__":
    main()
