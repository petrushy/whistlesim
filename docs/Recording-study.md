# Recording studies

Use a study to compare a measured instrument with a baseline model and explicit hypotheses about its physics. Each variant starts with a named instrument and applies the listed overrides. The Golden study holds geometry fixed. A study exports importable candidates and comparison data. It leaves the choice of a candidate to the experimenter.

## Running the Golden study

From the repository root, build WhistleCheck and use Python 3.11 or newer with NumPy and SciPy. Install Matplotlib too if you want the PNG plots.

```sh
cmake --build build --target WhistleCheck
python3 tools/recording_study.py tools/Real-examples/golden-study.json /tmp/golden-study --plots
```

The output path must be a new directory. Use `--whistlecheck /path/to/WhistleCheck` for another build. `report.json` contains inputs, the clock mapping, per-span coverage, pitch and harmonic errors, register changes, and attack or release timing. Each pressure rendering includes the command's log, aligned 32-bit float model WAV, pressure and register CSV, and per-frame spectra. The WAV can retain peaks above full scale. Use playback attenuation when needed. The recording and model each have residual WAV clips. Candidates at the output root can be imported in the Instrument tab. Their overrides are already applied.

## Defining a study

Start with [the Golden manifest](../tools/Real-examples/golden-study.json). Paths to WAVs, CSVs and instrument files are relative to the manifest. Each variant has a unique ID, a built-in preset name or `.whistle` path, and optional numeric `overrides` using WhistleCheck names. Use `hypothesis` to record the expected physical effect. For geometry experiments, supply a separate instrument file or use `windway` and `edge` in millimetres, or `wallloss` as a multiplier of the model's nominal loss. Paired playback uses that geometry as supplied. `mass`, `friction` and `vortex` multiply the loaded preset values. The other accepted voicing settings set their fields directly.

For a take with paired audio and WARBL pressure CSV, annotate ordered, non-overlapping spans. Specify the actual chart pattern in each span, including venting. Use the same fingering throughout a span, including any register breaks. A low-register note label is also accepted when it identifies the intended fingering. Label the span `steady`, `ramp`, `attack` or `release`. Give the model pre-roll in a quiet portion for a fresh attack. End an attack span while the tone is still steady. For a release, start in the steady portion and end in the following quiet. Each span starts with a fresh model.

The optional `breath_ms` averages the pressure around each lookup. The default uses the nearest sensor frame. The Golden ramp take uses 20 ms to reduce measurement noise. `zero_counts` overrides the modal resting value, which is useful if the recording spends little time unblown. If you have sync markers, supply `"sync": {"offset_ms": ..., "drift_ppm": ...}`. The mapping is device milliseconds = offset + audio seconds × 1000 × (1 + drift × 10⁻⁶). Otherwise the renderer estimates alignment from pressure and sound envelopes and reports the match at each end. Use multiple distinct pulses near the ends and record quiet with a fixed microphone position and gain. For attack timing against breath, prefer a known clock mapping. For an audio-only scale, omit `pressure` and `spans` to use the normal scale comparison. Analysis uses the first audio channel.

Record several repetitions and keep a separate take for evaluating any parameter changes chosen during analysis. Treat nearby frames from one ramp as repeated measurements of that ramp. The Golden manifest explores fixed hypotheses on one sustained take and a separate transient take. It does not estimate cross-instrument accuracy.

## Interpreting the outputs

- **Register behavior.** Register estimates use the model bore's predicted resonances and 50 ms pitch updates. A change requires two consecutive labels. Mixed-register frames and brief excursions can be ambiguous, especially around a break. The transition plot shows the pressure and local slope at each detected change. Inspect the time trace when a take crosses registers more than once.
- **Timbre at the same pressure.** The renderer and recording share the pressure timeline. Compare harmonics and residual bands only where the pitch tracks agree within 150 cents, and inspect the coverage beside every error metric. The harmonic error uses H2–H8 relative to H1, with a −65 dB floor. The signed spectral errors show which partials are too strong or weak. A relative level or spectrum from an uncalibrated mic cannot establish source loudness.
- **Residual audio.** A 40 ms overlap-add analysis suppresses bins around locally tracked harmonics. When pitch is unclear it retains the frame. The residual contains breath noise, possible tone leakage, room sound and nonperiodic transients. At high harmonics the rejected bands are wider. Inspect the residual waveform or audio alongside the pitch track, especially near register breaks. The attack residual metric uses the first 30 ms after each signal's own 10% level crossing, relative to its own steady level.
- **Transient timing.** The 10–90% duration uses each signal's own steady level and can be compared without knowing absolute gain or exact pressure timing. Pressure at onset should be checked against clock alignment and any pressure sensor lag. The model uses the recorded mouth pressure as its input, which does not directly measure the jet speed or where the jet strikes the edge.
- **Mechanism checks.** Start by asking whether a term helps where it is supposed to help and whether it makes another behavior worse. For example, switch off upper-band jet gain and inspect the same ramps, then compare windway inertia or the starting-jet noise term on the attacks. Reuse the same spans and baseline when testing a change to the model implementation. Keep the two binaries and specify each path in its variant’s optional `whistlecheck` field. The report records hashes of the binaries and inputs.

## First Golden run

The four labeled ramps and seven attacks in the manifest are a small sample. Use these results as leads for changes to the physical model.

- **Register persistence.** The baseline matches 83% of the labeled, voiced register frames across the four ramps. Removing extra gain above the jet band drops agreement to 65%. On E, the baseline breaks into the octave at about 733 Pa versus 688 Pa in the recording, and falls back at 578 Pa versus 403 Pa. The corresponding G return is about 829 Pa versus 495 Pa. The baseline also makes several low-pressure octave excursions on G. Inspect the relative gain and phase of the competing resonances as the pressure falls. A global increase in jet gain risks making the low-pressure excursions worse.
- **Sharp attacks.** In the five selected lower-register sharp attacks, the median 10–90% rise is 16 ms recorded and 98 ms in the baseline. Removing the model's windway inertia leaves the median at 98 ms. Removing the low-Reynolds gain reduction brings it to 78 ms, with a much slower E soft attack. Those results point to the growth of oscillation during startup and how it depends on pressure and the state of the bore. Test how quickly the low and upper modes grow under separately timed pressure steps and tongued attacks.
- **Attack residual.** The same sharp attacks have a median 2–4 kHz onset residual of −17.3 dB relative to the later steady RMS, compared with −27.9 dB in the baseline. Adding the existing chiff term raises the modeled residual to −24.3 dB and the median rise to 106 ms. Inspect the residual spectrogram alongside harmonic build-up before changing the noise spectrum or the coupling of noise into the bore. The residual includes material the pitch tracker cannot separate during a chirp.
- **A different jet model.** Switching to the existing dispersive stability-theory jet with the other settings held fixed gives a median 4 ms rise on the selected sharp attacks, but drops ramp register agreement to 74% and often overblows early. On the fixed E fingering it enters the octave around 411 Pa, compared with 688 Pa in the recording. The speed of excitation and selectivity between bore modes both need to be tested when changing the jet response.
- **Release.** On the selected G release the 90–10% level decay is about 38 ms recorded and 48 ms in the baseline. One release is insufficient for a model change. Repeated fixed-finger cutoffs at several starting pressures would help separate the passive bore decay from any continued jet drive.

For testing new code, keep this manifest fixed and compare two builds. For a stronger empirical check, capture several low D, E and G ramps at prescribed slow and fast rates with independent sync, and hold back an entire second take. Use identical pressure trajectories when testing each model build. Keep the low-pressure G excursions and second-register returns visible alongside the harmonic and residual metrics.

## Timbre from soft to strong

Run the [Golden timbre study](../tools/Real-examples/golden-timbre-study.json) with the same command and a fresh output directory. It compares three ramps and the soft, medium and strong repeats of E5, F♯5 and G5 on a separate take. For ramps, `harmonics_by_pressure` contains paired H2–H8 medians in quarter-octave pressure bins, within stable registers. It gives the change between the lowest and highest usable bins and the fitted dB change per pressure doubling when there is enough coverage. Rising and falling curves use a 50 Pa/s deadband. For held notes, `steady_harmonics_db` gives medians over frames where both sounds play the same pitch.

The fourth harmonic moved in opposite directions from soft to strong on all three notes in the separate take. Changes are in dB relative to the fundamental.

| Note | Golden | Baseline | Jet bend disabled |
| --- | ---: | ---: | ---: |
| E5 | +14.5 | −8.7 | +7.5 |
| F♯5 | +7.5 | −8.4 | +6.4 |
| G5 | +8.5 | −1.7 | +5.5 |

Disabling jet bend restores the direction of change, while the fourth harmonic stays much weaker than in the recording. On the five lower-register sharp attacks, median rise was 16 ms recorded, 98 ms in the baseline and 94 ms with bend disabled. The comparison points to pressure-dependent jet–edge asymmetry for harmonic shape and a separate startup-growth problem for attacks. The recorded spectra do not directly measure the jet’s position or width at the edge.

Use pressure in Pa to reproduce a physical-model experiment. For playing feel, also compare trajectories from soft to strong within each instrument’s usable breath range. Prioritize harmonic change, clean register transitions and return, and attack and re-attack response. WhistleSim’s breath mapping can set the effort required of the player independently of these checks.

## Experimental pressure-dependent jet offset

The `edgesweep` voicing option adds an effective jet–edge offset as jet speed increases, in millimetres. It is stored as `jetEdgeSweep_mm` in an instrument file. The experimental version ramps the offset between 0.62 and 1.04 times the instrument's reference jet speed. These bounds are a diagnostic choice, not a measurement of jet position.

In the Golden studies, `bend=0 edgesweep=0.18` was the best trade-off among the tested candidates. On the repeated E5, F♯5 and G5 notes, mean absolute error in the soft-to-strong changes of H2–H6 fell from 8.9 to 6.6 dB. The fourth harmonic still changed too little and fell slightly with pressure on two of the three notes. On separate ramps, both this version and the baseline matched 947 of 1,140 voiced register frames. On five sharp attacks the median model rise fell from 98 to 60 ms, compared with 16 ms recorded. Larger offsets gave a closer steady spectrum in some cases, but caused more wrong-register frames on the ramps.

Use the rebuilt desktop app to import the baseline and experiment for an A/B. The comparison to listen for is whether the tone opens up over a short phrase at the same comfortable effort, with repeated notes and octave returns still controllable. An older build cannot apply the new voicing field.

### Listening follow-up

A live play-through described preset B as overprocessed and mellow in places. The three-breath scale confirms a broader mismatch that the per-harmonic average hid. Relative to H1, the combined power of H4–H8 rises as the recorded player leans into the note, while it falls in both model presets. The study now reports this combined power in each matched pressure bin and on held notes.

| Note | Golden | Preset A | Preset B |
| --- | ---: | ---: | ---: |
| E5 | +14.2 dB | −8.1 dB | −3.8 dB |
| F♯5 | +3.5 dB | −7.0 dB | −6.2 dB |
| G5 | +2.9 dB | −7.3 dB | −7.4 dB |

Keep B as an experimental comparison. Removing slow-jet growth and increasing high-frequency jet gain recovered the direction on F♯5 alone in this screening. A fixed-pressure E5 test near the strongest repeat also showed that doubling jet gain made H3 much stronger while H4 changed by about 1 dB. Inspect both the spectrum of the jet drive and the harmonic transfer through the window, bore and radiation before interpreting the result as a gain problem. These are comparisons with the study takes. The exact phrase from the live play-through was unavailable.
