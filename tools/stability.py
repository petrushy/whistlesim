"""stability.py <rec.wav> <warbl.csv> <model.wav>...

Tone stability on a live breath: for each held note of a recording (2 s or longer), the wobble of pitch (cents)
and level (dB) over its middle, with the slow drift removed (a 200 ms moving average), in the recording and in
model renderings on the recording's timeline (WhistleCheck swell <wav> <preset> pressure=<csv> breath=0 tune
wav=<prefix>). The breath's own wobble (%, the same way) is listed for reference. A model that amplifies the
breath's small fluctuations more than the real whistle does shows up here, which steady or smoothly swept checks
(transition, glide, breath) can't see. Needs numpy and scipy.
"""
import os, sys
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import attacks as A

HOP = 0.01

def detrended_rms(x, n=20):
    x = np.asarray(x, float)
    ok = np.isfinite(x)
    if ok.sum() < 3 * n: return np.nan
    x = x[ok]
    trend = np.convolve(x, np.ones(n) / n, mode='same')
    return float(np.sqrt(np.mean((x - trend)[n:-n] ** 2)))

def tracks(x, rate, t0, t1, f0):
    lv, pc = [], []
    for t in np.arange(t0, t1 - 0.04, HOP):
        seg = x[int(t * rate): int((t + 0.04) * rate)]
        lv.append(20 * np.log10(np.sqrt(np.mean(seg ** 2)) + 1e-12))
        hz, c = A.pitch(seg, rate, fmin=f0 * 0.7, fmax=f0 * 1.4)
        pc.append(1200 * np.log2(hz / f0) if hz > 0 and c > 0.7 else np.nan)
    return np.array(lv), np.array(pc)

def main():
    rec, csv, models = sys.argv[1], sys.argv[2], sys.argv[3:]
    rate, x = A.load_wav(rec)
    pt, pp = A.load_csv(csv)
    a, b, _, _ = A.align(x, rate, pt, pp)
    ev, _, _ = A.find_events(x, rate)
    mx = [A.load_wav(m) for m in models]
    names = [os.path.basename(m).replace('-tune.wav', '') for m in models]
    print(f"{'note':4} {'t':>6} {'breath%':>7} | {'rec c':>6} {'rec dB':>6} | " + " | ".join(f"{n[:16]:>16} c    dB" for n in names))
    sums = [[[], []] for _ in range(len(models) + 1)]
    for t0, t1 in ev:
        if t1 - t0 < 2.0: continue
        s0, s1 = t0 + 0.5, t1 - 0.3
        f0, _ = A.pitch(x[int((s0 + 0.5) * rate): int((s0 + 0.6) * rate)], rate)
        if f0 <= 0: continue
        note, _ = A.name(f0)
        ts = np.arange(s0, s1, HOP)
        ms = a + b * ts * 1000
        p = np.interp(ms, pt, pp)
        bw = detrended_rms(p) / max(1.0, np.mean(p)) * 100
        lv, pc = tracks(x, rate, s0, s1, f0)
        row = [(detrended_rms(pc), detrended_rms(lv))]
        for mrate, m in mx:
            mlv, mpc = tracks(m, mrate, s0, s1, f0)
            row.append((detrended_rms(mpc), detrended_rms(mlv)))
        for k, (c, d) in enumerate(row):
            sums[k][0].append(c); sums[k][1].append(d)
        print(f"{note:4} {t0:6.1f} {bw:7.2f} | {row[0][0]:6.2f} {row[0][1]:6.2f} | " + " | ".join(f"{'':16} {c:5.2f} {d:5.2f}" for c, d in row[1:]))
    # The median says how steady a typical note is; the notes that wobble far more than the real ones (level
    # over 2x the recording's and over 0.3 dB, or pitch over 2x and over 2 c) are what a player hears as unstable.
    q = lambda v, x: np.nanpercentile(v, x) if np.isfinite(v).any() else np.nan
    rc, rd = np.array(sums[0][0]), np.array(sums[0][1])
    print(f"\nwobble (median / 90th percentile): recording {q(rc, 50):.2f} / {q(rc, 90):.2f} c, {q(rd, 50):.2f} / {q(rd, 90):.2f} dB")
    for k, n in enumerate(names):
        mc, md = np.array(sums[k + 1][0]), np.array(sums[k + 1][1])
        loud = int(np.sum((md > 2 * rd) & (md > 0.3)))
        pitchy = int(np.sum((mc > 2 * rc) & (mc > 2.0)))
        print(f"  {n:24} {q(mc, 50):.2f} / {q(mc, 90):.2f} c, {q(md, 50):.2f} / {q(md, 90):.2f} dB;"
              f" unsteady notes: level {loud}, pitch {pitchy} of {len(md)}")

if __name__ == '__main__':
    main()
