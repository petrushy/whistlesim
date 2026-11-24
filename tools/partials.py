"""partials.py <attack_compare prefix>.pkl <rec.wav> <model-follow.wav>... [plot=<png>]

Attacks partial by partial: a complex Morlet wavelet (6 cycles) at the note's fundamental, its octave and third
harmonic follows each partial's level through the first 300 ms of every attack found by attack_compare.py, in the
recording and in model renderings on the same timeline. Per attack and per source:
  grow1    the fundamental's growth (dB/ms), fitted from 40 dB to 10 dB below its steady level
  t1       when the fundamental reaches 20 dB below its steady level (ms from the recording's 10 % point)
  blip     how far the octave rises above the fundamental in the first 150 ms (dB; > 0: the attack starts on it)
  under    the fundamental's level at the octave's peak, relative to its steady level (dB): is it already there?
  dip      the lowest total level after the first peak and before settling, relative to the steady level (dB)
Needs numpy and scipy (and matplotlib for plot=).
"""
import os, sys, pickle
import numpy as np
import scipy.signal as sg
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import attacks as A

def morlet_env(x, rate, f, cycles=6.0):
    """|wavelet coefficient| of x at frequency f (amplitude units of a sinusoid at f)."""
    sigma = cycles / (2 * np.pi * f)
    t = np.arange(-4 * sigma, 4 * sigma, 1 / rate)
    w = np.exp(2j * np.pi * f * t) * np.exp(-t ** 2 / (2 * sigma ** 2))
    w /= np.sum(np.abs(w)) / 2
    return np.abs(sg.fftconvolve(x, w, mode='same'))

def partial_tracks(x, rate, t0, f0, pre=0.05, post=0.6, hop=0.001):
    seg = x[int((t0 - pre) * rate): int((t0 + post) * rate)]
    out = {}
    for k in (1, 2, 3):
        e = morlet_env(seg, rate, k * f0)
        step = int(hop * rate)
        out[k] = 20 * np.log10(e[::step] + 1e-9)
    tt = (np.arange(len(out[1])) * hop - pre) * 1000
    return tt, out

def measures(tt, tr):
    steady = (tt > 350) & (tt < 550)
    s1 = np.median(tr[1][steady]); s2 = np.median(tr[2][steady])
    l1 = tr[1] - s1
    m = {}
    # growth of the fundamental: from -40 to -10 dB re steady, first crossing
    try:
        a = np.where(l1 > -40)[0][0]; b = a + np.where(l1[a:] > -10)[0][0]
        m['grow1'] = (l1[b] - l1[a]) / max(1.0, tt[b] - tt[a]) if b > a else np.nan
        m['t1'] = tt[a + np.where(l1[a:] > -20)[0][0]]
    except IndexError:
        m['grow1'] = m['t1'] = np.nan
    early = (tt > -10) & (tt < 150)
    rel = tr[2] - tr[1]
    m['blip'] = float(np.max(rel[early]))
    kpk = np.where(early)[0][np.argmax(tr[2][early])]
    m['under'] = float(l1[kpk])
    tot = 10 * np.log10(10 ** (tr[1] / 10) + 10 ** (tr[2] / 10) + 10 ** (tr[3] / 10))
    stot = np.median(tot[steady])
    first = np.where(tot - stot > -6)[0]
    if len(first):
        f0i = first[0]
        win = (np.arange(len(tt)) > f0i) & (tt < 300)
        m['dip'] = float(np.min(tot[win] - stot)) if win.any() else np.nan
    else:
        m['dip'] = np.nan
    return m

def main():
    pkl, rec = sys.argv[1], sys.argv[2]
    models = [a for a in sys.argv[3:] if not a.startswith('plot=')]
    plot = next((a[5:] for a in sys.argv[3:] if a.startswith('plot=')), None)
    recs, _ = pickle.load(open(pkl, 'rb'))
    srcs = [('recording', A.load_wav(rec))] + [(os.path.basename(m)[:14], A.load_wav(m)) for m in models]
    rows = []
    for r in recs:
        if r['len'] < 0.7: continue
        t0 = r['t'] + (r['t10'] if np.isfinite(r['t10']) else 0)
        row = {'t': r['t'], 'note': r['note'], 'hard': r.get('breath_rise_ms', 0) <= 40, 'oct': 1 if r['f0'] < 1150 else 2}
        for name, (rate, x) in srcs:
            tt, tr = partial_tracks(x, rate, t0, r['f0'])
            row[name] = measures(tt, tr); row[name]['tracks'] = (tt, tr)
        rows.append(row)
    names = [n for n, _ in srcs]
    keys = ['grow1', 't1', 'blip', 'under', 'dip']
    print(f"{'t':>6} {'note':4} k | " + " | ".join(f"{n[:14]:>14}: grow1    t1  blip under   dip" for n in names))
    for row in rows:
        print(f"{row['t']:6.1f} {row['note']:4} {'h' if row['hard'] else 's'} | " + " | ".join(
            f"{'':14}  {row[n]['grow1']:5.2f} {row[n]['t1']:5.0f} {row[n]['blip']:+5.0f} {row[n]['under']:+5.0f} {row[n]['dip']:+5.1f}" for n in names))
    print()
    for label, sel in (('octave 1 hard', lambda r: r['oct'] == 1 and r['hard']), ('octave 1 soft', lambda r: r['oct'] == 1 and not r['hard']),
                       ('octave 2', lambda r: r['oct'] == 2)):
        rr = [r for r in rows if sel(r)]
        if not rr: continue
        print(f"{label} ({len(rr)}), medians:")
        for n in names:
            med = {k: np.nanmedian([r[n][k] for r in rr]) for k in keys}
            blips = sum(1 for r in rr if r[n]['blip'] > 0)
            print(f"  {n:14} growth {med['grow1']:.2f} dB/ms, fundamental at -20 dB at {med['t1']:+4.0f} ms, octave above it in {blips}/{len(rr)},"
                  f" fundamental under the octave's peak {med['under']:+4.0f} dB, dip {med['dip']:+5.1f} dB")
    if plot:
        import matplotlib; matplotlib.use('Agg'); import matplotlib.pyplot as plt
        pick = [r for r in rows if r['oct'] == 1 and r['hard']][:6] + [r for r in rows if r['oct'] == 2][:2]
        fig, axes = plt.subplots(len(pick), len(names), figsize=(4.2 * len(names), 2.0 * len(pick)), sharex=True, sharey=True)
        for i, r in enumerate(pick):
            for j, n in enumerate(names):
                tt, tr = r[n]['tracks']
                s = np.median(tr[1][(tt > 350) & (tt < 550)])
                ax = axes[i][j]
                for k, c in ((1, 'tab:blue'), (2, 'tab:orange'), (3, 'tab:green')):
                    ax.plot(tt, tr[k] - s, color=c, lw=1, label=['fundamental', 'octave', 'H3'][k - 1])
                ax.set_ylim(-60, 15); ax.set_xlim(-30, 300); ax.grid(alpha=0.3)
                if i == 0: ax.set_title(n)
                if j == 0: ax.set_ylabel(f"{r['note']} {r['t']:.0f}s\ndB")
        axes[0][0].legend(fontsize=7, loc='lower right')
        for ax in axes[-1]: ax.set_xlabel('ms')
        fig.tight_layout(); fig.savefig(plot, dpi=80)

if __name__ == '__main__':
    main()
