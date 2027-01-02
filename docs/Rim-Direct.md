# Rim Direct research handoff

This experimental branch starts at Lift (3d01977). Keep it separate from
the release branch pending listening and playing tests. The priority is
fast, clean cuts and taps, responsive breath and natural finger vibrato.

## What is in this build

* A quadratic pressure loss at each tone-hole rim opposes flow in either
  direction, even at full lift. The implicit solve uses the current sample.
  The unit loss coefficient is an assumption. No lookahead or change to
  the control ramp was added. The acoustic response can still change.
* The starting eddy contribution to jet excitation scales with windway
  flow share. The earlier Rim experiment's pressure-dependent jet Q was
  dropped after the player reported a slower feel on Wooden.
* Fast lift damping remains an experimental control inherited from Lift.
  Set it explicitly to 0% for the reference and 8% for comparison.
  Older presets without the field can start at 15%. At 0% the rim loss
  and jet change still apply. Keep finger gap damping at 0% to isolate them.

## Two different audible problems

On one recorded single-hole cut, the peak above the preceding note fell
from about 9 to 4.3 dB while the excursion stayed around 52 ms.
Four repeated D6 to B5 lifts still sweep up toward B6 before settling.
The bore's upper resonance rises as the holes open. The jet initially
feeds that resonance, then the bore rings even when drive is removed.
Muting the jet also prevented the lower tone from taking over within
40 ms. Advancing the pressure drop alone did not remove the sweeps.

With the same recorded inputs at 48 kHz and 256 frames, the estimated
lower component overtook the upper at 26/28/32/34 ms with 0% damping
and 18/26/28/30 ms with 8%. These are fits to simulated incoming bore
pressure using frozen resonances, not hardware latency measurements.
Stronger damping can make a conspicuous level dip. Extra steady gap
loss worsened volume modulation during deep finger vibrato. Reducing
jet convection from 0.60 to 0.45 changed 35 of 171 synthetic ending
pitches by over 50 cents. Avoid applying those changes globally.

## Windway friction and next experiments

The default 1.0 applies the full estimated boundary-layer flow reduction
(dd741b5) and low-speed viscous braking (22eb1ff). It is not a measured
calibration. The two effects share a slider. This branch retains both
and leaves all defaults unchanged.

At 96 kHz and 32 frames with headroom, 1.0 to 0.5 gave Wooden a median
2.1 dB increase and 8.5 ms earlier pitch and level settling on 18
synthetic starts. TEST G gained 1.4 dB and 3 ms on 17 matched starts.
One Wooden and nine TEST G ending pitches changed by over 50 cents
across 171 transitions. All four recorded sweeps remained audible.
Reducing only the flow correction while keeping braking at full strength
reproduced the Wooden attack benefit in an offline probe.

1. Test independent flow correction with full release braking. Compare
   1.0 and 0.5 with loudness matched and verify releases, tuning,
   register breaks, attacks and ornaments on both instruments.
2. Probe competition between resonances using paired replays with
   identical noise seeds and a small controlled excitation. Measure
   whether upper-mode damping changes lower-mode growth or initial level.
3. Compare against v0.6.1 (028615f) and play live before promoting any
   change. Check PlayerTest, PlayedTuningTest and PresetTuningTest.

The original checkout has a local Whistle-chop-investigation.txt log,
build/jet-probe/chop42 scripts and build/Chop-review listening files.
Keep recordings, reference videos, personal presets and renders local.
