// The physical description of a fipple flute (whistle, recorder). Both the real-time model (WhistleModel) and
// the tuning calculator (Acoustics) are built from this, so changing the instrument means changing these numbers.
// All lengths are in metres.

#pragma once

#include "Common.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <string>
#include <vector>

namespace whistle
{

// Tone holes, one per WARBL finger sensor, in this order: left thumb (on the back), L1-L3, R1-R4.
// An instrument uses some of them (e.g. a whistle L1-R3); the others are plugged (disabled).
constexpr int kNumHoles = 8;
// The upper octave vent (Geometry::upperVent): a hole with no finger of its own, numbered after the finger holes.
constexpr int kUpperVent = kNumHoles;
constexpr std::array<const char*, kNumHoles> kHoleNames { "LT", "L1", "L2", "L3", "R1", "R2", "R3", "R4" };
constexpr double kSpeedOfSound = 345.0;  // Air inside a played whistle is a little warmer than the room.
constexpr double kAirDensity = 1.2;
constexpr double kAirViscosity = 1.85e-5;

// WARBL sensor index for each hole (see warbl::holeName()), and for the bell sensor at the foot.
constexpr std::array<int, kNumHoles> kSensorForHole { 8, 7, 6, 5, 4, 3, 2, 1 };
constexpr int kBellSensor = 0;

struct ToneHole
{
    bool enabled = false;   // A disabled hole is plugged: as if it weren't drilled.
    double position = 0.0;  // Centre of the hole, measured from the window edge (labium) towards the foot.
    double diameter = 0.0;
};

// Which fingering chart the tuning table, tuner and checks use (the sound never uses it).
enum class FingeringChart
{
    whistle,          // Six holes, L1-R3 (also the Härjedalspipa's: its scale is a tuning, Temperament::harjedal...)
    baroqueRecorder,  // Thumb and seven holes, baroque fingering
    registerKey,      // A cylindrical reed pipe's: the whistle's six holes, and the thumb hole as a register vent (a
                      // clarinet's register key): covered the low register, open the same fingering a twelfth up
    octaveKey         // A conical reed pipe's: the same, but a cone overblows to the octave (a saxophone's or an
                      // oboe's octave key): open, the same fingering an octave up
};

// The pitches the tuner aims each note at (cents from equal temperament, by the note's degree above the lowest note).
enum class Temperament
{
    equal,
    meantone,     // Quarter-comma meantone, its chain of narrow fifths centred on the lowest note
    just,         // Just intonation (5-limit) of the major scale on the lowest note
    bestForKeys,  // The chords of the keys that count (TuningGoal::keys) as pure as least squares can make them
    // Traditional scales. The Härjedalspipa's (a Swedish duct flute, on A#), as two sources give it; no primary
    // measurement was found: Swedish Wikipedia II -20, III +35, VI -20; English Wikipedia III, VI and VII 20-25 c
    // flat (taken as -22.5).
    harjedalSwedish,
    harjedalEnglish,
    custom        // TuningGoal::custom: the player's own offsets, by degree
};

// What the tuner aims for, and what it counts: part of the instrument (the Tuning workshop tab sets it), saved with it.
struct TuningGoal
{
    Temperament temperament = Temperament::equal;
    double towardEqual = 0.0;  // 0-1: how far the temperament is pulled back to equal (1 = equal)
    std::array<double, 12> custom {};  // Cents from equal by degree above the lowest note, for Temperament::custom

    // How much each key counts (0-1), by its tonic's semitones above the instrument's lowest note: 0-11 major,
    // 12-23 minor (on a D whistle: 0 = D, 5 = G, 12 + 9 = Bm, 12 + 2 = Em). Its scale's notes count more in the tuner,
    // and with bestForKeys its chords set the temperament. By default the home key alone, as a whistle's scale.
    std::array<double, 24> keys { { 1.0 } };

    // Fingerings whose part in the tuning differs from the chart's default (ChartFingering::counts), by
    // fingeringId: true = counts, false = shown but left out.
    std::map<std::string, bool> fingerings;

    // Whistles: L1's size (when the tuner may set it) serves high D with L1 open (oxxxxx) rather than the
    // cross-fingered C natural (oxxooo), which then counts only a tenth and is left to half-holing.
    bool topHoleForHighD = false;

    // The breath each note is tuned at (PlayedTuning). Without a learned breath: where in the pressures the note
    // sounds at, 0 = its softest (where it comes within 15 dB of its loudest), 1 = its strongest, 0.5 the (geometric)
    // middle; one for the low octave, one for
    // the octaves above.
    std::array<double, 2> breathPosition { { 0.35, 0.1 } };
    // The player's own breath, learned by playing (Tuning workshop tab): the model's pressure (Pa) each fingering was
    // held at, by fingeringId. Used, where there is one, when useLearnedBreath is on.
    bool useLearnedBreath = false;
    std::map<std::string, double> learnedBreath;
    // Weights the player typed in (0-1, by fingeringId), in place of the ones the keys give.
    std::map<std::string, double> weights;

    // The note the instrument is tuned to have as its lowest (MIDI; the key and octave chosen); -1: the note its bore
    // plays (files from before this was kept, and the built-in presets).
    int lowestNote = -1;
    // The tuner's options: also set the hole sizes the chart marks, and shape the head section.
    bool tuneHoleSizes = true;
    bool shapeHead = true;

    static constexpr int kMinor = 12;
};

// What sets the air in the bore vibrating.
enum class Mouthpiece
{
    fipple,  // A jet across a window, the bore open there: a whistle or recorder (the fipple fields below)
    reed     // A single beating reed at a closed top end: a reed pipe (the reed fields below)
};

struct Geometry
{
    std::string name;
    Mouthpiece mouthpiece = Mouthpiece::fipple;

    // Bore: from the window to the open foot. The diameter changes linearly from top to foot.
    double boreLength = 0.27;
    double boreDiameterTop = 0.012;
    double boreDiameterFoot = 0.012;

    // Optional head section (e.g. a narrower bore around the fipple, as in Golden whistles): from the window
    // down to headLength the diameter goes linearly from headDiameter to the bore's own diameter there.
    // headLength = 0 means no head section. headStraightLength: the head keeps headDiameter this far from the
    // window and only then blends into the bore (a measured Golden: 14 mm straight, then a 4 mm change);
    // 0 = it blends all the way from the window.
    double headLength = 0.0;
    double headDiameter = 0.012;
    double headStraightLength = 0.0;

    std::array<ToneHole, kNumHoles> holes {};
    // A conical reed pipe's second octave vent, as a saxophone has: one vent can't serve every note, because the
    // octave's pressure node moves up the bore as the notes rise. With it the thumb (the octave key) opens the thumb
    // hole, the lower vent, while the third front hole is covered, and this one, higher up, once it is open (the
    // saxophone's G key switches its two vents so). Disabled: the thumb hole alone.
    ToneHole upperVent {};
    double wallThickness = 0.0005;  // Sets the height of the tone hole chimneys.
    bool bellClosesFoot = false;    // The bell sensor covers the open foot (recorder technique).
    FingeringChart chart = FingeringChart::whistle;
    int chartTranspose = 0;  // Semitones from the chart's base pitch (recorder: C5); does not shift the audio.
    double referenceA = 440.0;  // Hz: the pitch standard the instrument is tuned to (A4)
    TuningGoal tuning;          // What the tuner aims for (temperament, keys, fingerings)

    // Fipple (mouthpiece). The windway ends in a flat jet that crosses the window and hits the edge (labium).
    double windwayHeight = 0.001;    // Jet thickness at the flue exit (h).
    double windwayLength = 0.018;    // Mouth end to flue exit: the air the breath accelerates, and its friction.
    double windowLength = 0.005;     // Flue exit to the edge (W): sets how long the jet takes to cross.
    double windowWidth = 0.008;      // Width of the jet and window.
    double edgeOffset = 0.0001;      // Edge position relative to the jet centre line (y0); positive = into the pipe.

    // Single reed (Mouthpiece::reed). The breath flows into the bore through the slit between the reed and the lay
    // (Bernoulli); the pressure difference across the reed pushes it shut, so blowing harder narrows the slit, and at
    // the closing pressure it is shut. The bore is closed at the top, as a clarinet's or a hornpipe's.
    double reedOpening = 0.0004;          // Slit height at rest (m)
    double reedWidth = 0.012;             // Slit width (m)
    double reedClosingPressure = 3000.0;  // Mouth pressure that shuts the reed at rest (Pa): its stiffness x opening
    double reedFrequency = 2000.0;        // The reed's own resonance (Hz), when its motion is simulated
    double reedDamping = 0.35;            // Its damping (q in y'' + q w y' + w^2 y): ~0.3-0.4 with a lip on it
    double reedArea = 0.0001;             // The reed's moving area (m^2): the air it pushes as it moves

    double wallLoss = 1.0;  // Viscous and thermal losses at the bore wall: 1 = smooth metal, more for rough walls.

    // Tuning slide: how far the head is pulled out from where the instrument was made (m; negative = pushed in).
    // It adds that much tube at the joint (slideJoint()), so boreLength and every hole position already include it
    // (setSlide in Acoustics moves them); the bore's taper belongs to the tube as made, without the slide.
    double slide = 0.0;
    double slideJoint() const { return headLength; }  // Below the head section: the fipple part moves as one

    double radiusAt (double x) const
    {
        const double madeLength = boreLength - slide;
        const auto body = [this, madeLength] (double at)
        {
            // Below the joint the tube is the made one moved down by the slide; the inserted part is as wide as the
            // bore at the joint.
            const double joint = slideJoint();
            const double made = at <= joint ? at : std::max (joint, at - slide);
            const double t = limit (0.0, 1.0, made / madeLength);
            return 0.5 * (boreDiameterTop + t * (boreDiameterFoot - boreDiameterTop));
        };
        if (headLength > 0.0 && x < headLength)
        {
            const double straight = limit (0.0, headLength, headStraightLength);
            if (x <= straight)
                return 0.5 * headDiameter;
            const double t = limit (0.0, 1.0, (x - straight) / (headLength - straight));
            return 0.5 * headDiameter + t * (body (headLength) - 0.5 * headDiameter);
        }
        return body (x);
    }

    double windowArea() const { return windowLength * windowWidth; }

    // Effective acoustic length of the window opening (its "plug" of air plus end corrections on both sides).
    double windowEffectiveLength() const
    {
        const double equivalentRadius = std::sqrt (windowArea() / kPi);
        return 0.001 + 1.7 * equivalentRadius;
    }

    // Effective length of an open tone hole: chimney plus the inner correction, the matching volume and the
    // radiation of a hole drilled through a thick wall (Lefebvre & Scavone 2012, Eqs. 31, 8 and 11; d = b / a).
    // Keefe's (1990) t + b (1.4 - 0.58 d^2), used before, is ~0.2 mm longer for holes as large as a whistle's.
    // Against finger taps on a measured Golden these and the series lengths below brought the open-hole notes'
    // resonances from 7-16 c to within ~10 c of the real tube's (rms 8.6 -> 6.0 c).
    // A hole by number: the finger holes, then the upper vent (kUpperVent).
    const ToneHole& hole (int index) const { return index == kUpperVent ? upperVent : holes[(size_t) index]; }

    // The finger hole whose opening switches the octave key to the upper vent: the third front hole in use (L3 on
    // L1-R3), or -1 without an upper vent.
    int ventSwitchHole() const
    {
        if (! upperVent.enabled || ! holes[0].enabled)
            return -1;
        for (int i = 1, front = 0; i < kNumHoles; ++i)
            if (holes[(size_t) i].enabled && ++front == 3)
                return i;
        return -1;
    }

    // How open a hole is (0-1), given how open the finger holes are: with an upper vent, the thumb's opening goes to
    // the thumb hole while the switching hole is covered and to the upper vent as it opens.
    template <typename Openings>
    double openingOf (int index, const Openings& fingers) const
    {
        const int sw = ventSwitchHole();
        if (sw < 0)
            return index == kUpperVent ? 0.0 : (double) fingers[(size_t) index];
        const double thumb = fingers[0], switched = std::clamp ((double) fingers[(size_t) sw], 0.0, 1.0);
        if (index == 0)
            return thumb * (1.0 - switched);
        if (index == kUpperVent)
            return thumb * switched;
        return fingers[(size_t) index];
    }

    double holeEffectiveLength (int index) const
    {
        const double b = 0.5 * hole (index).diameter;
        const double a = radiusAt (hole (index).position);
        const double t = std::max (wallThickness, 0.0003), d = b / a;
        const double inner = b * (0.822 - 0.095 * d - 1.566 * d * d + 2.138 * d * d * d - 1.640 * d * d * d * d + 0.502 * d * d * d * d * d);
        const double matching = b * d * (1.0 + 0.207 * d * d * d) / 8.0;
        const double radiation = b * (0.822 - 0.47 * std::pow (b / (a + t), 0.8));
        return t + inner + matching + radiation;
    }

    // Series length of a tone hole, between closed (0) and open (1): negative, the bore acts a little shorter
    // across a hole (~0.4 mm for a whistle's). Lefebvre & Scavone (2012), Eqs. 33 and 34.
    double holeSeriesLength (int index, double openness) const
    {
        const double b = 0.5 * hole (index).diameter;
        const double a = radiusAt (hole (index).position);
        const double t = std::max (wallThickness, 0.0003), d = b / a;
        const double open = b * d * d * (-0.35 + 0.06 * std::tanh (2.7 * t / b));
        const double closed = b * d * d * (-0.12 - 0.17 * std::tanh (2.4 * t / b));
        return openness * open + (1.0 - openness) * closed;
    }
};

struct Material
{
    std::string name;
    double wallThickness;
    double wallLoss;
};

// Material mostly matters through wall thickness (tone hole chimney height) and surface roughness.
const std::vector<Material>& materials();

// How the jet behaves (see WhistleModel) and the output level: part of an instrument's character.
struct Voicing
{
    float jetStrouhal = 0.02f;   // Frequency the jet amplifies most, as f h / U
    float jetConvection = 0.6f;  // Speed of disturbances along the jet, relative to the jet speed
    float breathNoise = 0.05f;   // Turbulence at the jet and edge (grows with jet speed)
    float outputGainDb = 0.0f;
    float directNoise = 0.0f;    // How much of the edge noise escapes straight from the window
    // The windway's physics, 1 = as computed from its size, 0 = off (jet speed follows the pressure at once,
    // no friction): kept adjustable because WARBL's own mouthpiece already smooths the breath a little.
    float windwayMass = 1.0f;      // The air in the windway has to be accelerated (~1 ms)
    float windwayFriction = 1.0f;  // Boundary layers on the windway walls carry less flow than the jet core
    // Loss from vortices shed where the sound flows round the edge, as a multiple of Verge's 1/2 rho (v / 0.6)^2.
    // It is what limits the low notes' loudness: lower = fuller, louder low notes (with more odd harmonics).
    float vortexLoss = 1.0f;
    // Extra breath noise while the jet is starting and not yet steered by the sound (the attack "chiff"), as a
    // multiple of the breath noise: 0 = none.
    float attackChiff = 0.0f;
    // The viscous resistance of the thin gap under a finger just above a hole, as a multiple of the computed one:
    // 0 = off (a barely lifted finger already lets the hole act), 1 = physical (it leaks almost nothing at first).
    float fingerGapDamping = 0.0f;
    // Loss in the air rushing through an open hole, which separates from the hole's edges (as at the window, a
    // multiple of 1/2 rho (v / 0.6)^2, here taken at the flow's amplitude, Dalmont et al. 2002). It grows with the
    // flow's speed, so it matters in a small hole at high sound levels: a reed pipe's register vent, where it damps
    // the low register so the reed jumps to the next. 0 = off (the whistles: their holes are wide and the sound weak).
    float holeFlowLoss = 0.0f;
    // The jet's amplification of the sound's push on its way across the window, as a multiple of the computed one
    // (Rayleigh growth, e^(0.38 W / h)): higher = the jet swings further across the edge, a richer, squarer tone.
    float jetGain = 1.0f;
    // How much more a slow jet amplifies (more disturbance wavelengths fit across the window): the growth's
    // exponent scales as (U_ref / U)^this, U_ref being the jet speed whose band centre is the lowest note. 0 = the
    // same growth at any speed; 2/3 = a thin jet's long-wave theory. Soft notes come out richer, hard-blown ones
    // (the second octave) purer.
    float slowJetGrowth = 0.0f;
    // Band-pass stages in the jet's response (its preference for frequencies near the Strouhal number): each adds
    // selectivity but also phase shift, which narrows each register's pressure range.
    int jetStages = 2;
    // The jet widens on its way across the window, much more once it is turbulent (Reynolds number U h / nu above
    // ~1000, fully above ~3000): a turbulent plane jet's half-width grows by ~0.1 x the distance. As a multiple of
    // that, 0 = a jet of constant width (0.4 h). A wider jet at the edge switches less abruptly and carries more
    // flow: fast-blown notes (the second octave) come out louder and purer, as on real whistles.
    float jetSpreading = 0.0f;
    // Which jet: 0 = a band-pass around the Strouhal number above, a delay at jetConvection and a growth that
    // falls for fast jets (slowJetGrowth); 1 = the jet's linear stability theory for the windway's velocity
    // profile (JetStability: receptivity, growth and phase speed per omega h / U, dispersion included), as an
    // impulse response in units of h / U. With 1, jetGain scales the theory's deflection and jetStrouhal,
    // jetConvection, jetStages and slowJetGrowth are not used.
    int jetModel = 0;
    // The jet thins as it speeds up (the windway's boundary layers, ~ U^-1/2), so the band it amplifies moves up
    // faster than its speed: the band's centre goes as U (U / U_ref)^jetThinning, U_ref the speed whose band is the
    // lowest note. 0 = a jet of fixed thickness (centre in proportion to U). Real recorders play their second
    // octave at ~2 x the first octave's pressure, not the ~4 x a fixed thickness gives.
    float jetThinning = 0.0f;
    // jetModel 1: the omega h / U above which the jet's waves stop growing (they saturate within the window
    // rather than grow without limit as linear theory has them); the response fades out by 1.6 x this.
    float jetCutoff = 0.3f;
    // A slow jet drives the pipe less than jet theory says: real whistles start each note at a Reynolds number
    // U h / nu of ~1000-1700 (Real-examples/Golden-pressure-1-swells-*: D5 ~1000, B5 ~1400), where the standard
    // model, and the theory's jet, sound the low notes at half that breath (Auvray et al. 2012 find the same: its
    // onsets are off, its register changes right). The jet's amplification is scaled by 1 / (1 + (Re_low / Re)^4),
    // Re_low being this. It lifts the low notes' start most (they speak at the lowest jet speeds), and lets a high
    // note speak with more of a jet wavelength across the window than a low one, as recorded. 0 = off.
    float jetLowReynolds = 0.0f;
    // The jet's band-pass flattened above its centre: plus this x a high-pass at the centre (1 = as much gain above
    // the centre as at it), rolled off from jetFlatTop x the centre up (2 poles; 0 = not rolled off). A real jet
    // amplifies the pipe's higher resonances at least as much as the one near its band (jet theory: growth rises
    // with frequency up to its cutoff), which is what lets an upper register hold on down to ~0.6 x the pressure
    // where it took over (Real-examples/Golden-pressure-3-breaks-*: D6 back to D5 at ~335 Pa after breaking up at
    // ~560). The plain band-pass dropped back at ~1.6 x that. The roll-off keeps the second octave's own harmonics
    // (2 x the centre and up) from brightening it. 0 = the plain band-pass.
    float jetFlatAbove = 0.0f;
    float jetFlatTop = 0.0f;
    // A steady sideways push on the jet as it crosses the window, as the pressure difference across it that would
    // give it (Pa; positive bends the jet out of the pipe, which is the same as moving the edge further in). A thin
    // jet under a pressure difference dp is displaced by dp W^2 / (2 rho h U^2) at the edge, so the bend is large
    // for a slow jet and nearly gone for a fast one: the low register gets the even harmonics of an off-centre
    // edge and the second register comes out purer, as on recorded whistles (their second harmonic drops 8-21 dB
    // between the octaves; a fixed edge offset gives ~7). Below the jet speed the lowest note is played at (the
    // model's reference speed) the bend stays what it is there, and it levels off at the jet's half-width, so
    // notes still start at a soft breath. 0 = none.
    // A fitted law: what bends a real whistle's jet, and by how much, has not been measured.
    float jetBend = 0.0f;
    // How hard this instrument is blown, as a share of WARBL's breath response (Sensors tab): a recorder is blown
    // about half as hard as a whistle, but WARBL's mouthpiece feels the same for both. Only WARBL's breath is
    // scaled (not Play scale or playing from the screen, which give the model's own pressures).
    float breathScale = 1.0f;
    // And how it is spread: the instrument's pressure is breathScale x full x (WARBL's mapped breath / full)^breathCurve,
    // full being the breath response's full output (Sensors tab). 1 = as WARBL's response. Above 1, gentle breath
    // gives less pressure while full breath still gives breathScale x full: for an instrument whose low notes need
    // far less pressure than a whistle's but whose top notes need as much (a recorder's scale spans ~21x in
    // pressure, a whistle's ~8x).
    float breathCurve = 1.0f;
    // A finger landing on a hole, with or without breath. fingerTap: the air it pushes into the bore, as a multiple
    // of the physical amount (the hole's area x the finger's speed); the tube rings at its current resonances.
    // bodyKnock: how strongly the impact shakes the instrument's body, whose resonances (pitch in Hz, ring as a Q
    // factor) are what tells wood (low, short) from thin metal (high, ringing). 0 = off.
    // A reed mouthpiece's reed (Geometry::reedFrequency etc.): 0 = it follows the pressure across it at once (no mass,
    // the simplest model that plays); 1 = it moves as a mass on a spring, with damping, and stops against the lay, so it
    // lags the pressure near its own resonance and bounces when it shuts.
    int reedModel = 0;
    float fingerTap = 0.0f;
    float fingerSoftness = 4.0f;  // ms: how long a finger's push builds up, at an everyday tap (0.3 m/s); it then stops in a third of that
    float bodyKnock = 0.0f;
    float bodyPitch = 1000.0f;
    float bodyRing = 15.0f;
};

// The built-in instruments: the .whistle files in Presets/ (JSON, the format Export writes), built into the program,
// in file-name order; each whistle twice, on holes L1-R3 and L2-R4. `WhistleCheck code` retunes them and writes the
// files back; PlayedTuningTest checks they play in tune.
const std::vector<Geometry>& presets();

// The Härjedalspipa's tuning goal: its traditional scale (Swedish Wikipedia), the high tonic overblown with every hole
// covered, no cross-fingered seventh.
TuningGoal harjedalGoal();

// The lowest note a preset is tuned to (Hz, at its reference A): recorders C5 plus chartTranspose, whistles D5 (low
// whistles D4) plus chartTranspose (the Härjedalspipa A#4).
double presetLowestNote (const Geometry&);

// The voicing that goes with each preset (same order as presets()), from its file.
Voicing presetVoicing (size_t index);

// Puts the instrument's front holes (in order, keeping each hole's position and size) on WARBL's sensors
// starting at `firstHole` (1 = L1, 2 = L2, ...), e.g. a six-hole whistle on L2-R4 instead of L1-R3. The thumb
// hole is left as it is. Returns false (and changes nothing) if they don't fit.
bool moveFrontHoles (Geometry&, int firstHole);

// The first front hole in use (1 = L1 ...), or 0 if none.
int firstFrontHole (const Geometry&);

} // namespace whistle
