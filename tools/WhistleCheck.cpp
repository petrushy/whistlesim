// Checks the whistle acoustics and model without the app.
//
//   WhistleCheck tune             tune every preset to D (D5, or D4 for low D) and print the hole positions
//   WhistleCheck table            predicted resonances for the scale fingerings of every preset
//   WhistleCheck play [preset]    run the time-domain model at fixed fingerings and pressures, measure what it plays
//   WhistleCheck slide [hole] [Pa]  open one hole (1 = L1 ... 6 = R3) gradually (half-holing) and measure the pitch
//   WhistleCheck chart [preset]   every fingering of a standard whistle chart: predicted and played tuning
//   WhistleCheck head [preset]    how a narrower head section changes the second register's tuning
//   WhistleCheck scale [preset] [file.wav]  the app's test scale: plan, play, measure each note (and save it)
//   WhistleCheck noise [preset] [noise=] [direct=] [wav=]  breath noise vs. tone, airy notes below the threshold
//   WhistleCheck modes [preset]   which register (resonance) each fingering plays as the pressure rises to 8.5 kPa

#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_dsp/juce_dsp.h>

#include "SensorResponse.h"
#include "Whistle/Acoustics.h"
#include "Whistle/InstrumentFile.h"
#include "Whistle/JetStability.h"
#include "Whistle/PitchDetect.h"
#include "Whistle/ScalePlan.h"
#include "Whistle/PlayedTuning.h"
#include "Whistle/WhistleModel.h"

#include <cmath>
#include <functional>
#include <cstdio>
#include <string>

using namespace whistle;

namespace
{
std::string noteName (double hz)
{
    static const char* names[] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };
    const int midi = (int) std::lround (69.0 + 12.0 * std::log2 (hz / 440.0));
    return names[(midi % 12 + 12) % 12] + std::to_string (midi / 12 - 1);
}

double centsFromNearest (double hz)
{
    const double midi = 69.0 + 12.0 * std::log2 (hz / 440.0);
    return (midi - std::round (midi)) * 100.0;
}

// The presets' lowest notes: recorders C5, whistles D5 (low whistles D4), the Härjedalspipa A#4.
double lowestNote (const Geometry& g)
{
    return presetLowestNote (g);
}

// The chart's low-register fingerings.
std::vector<ChartFingering> lowRegister (const Geometry& g)
{
    std::vector<ChartFingering> out;
    for (const auto& c : chartFor (g.chart))
        if (c.reg == 1)
            out.push_back (c);
    return out;
}

void printTable (const Geometry& g)
{
    std::printf ("\n%s\n  fingering   register 1          register 2        2/1 ratio (cents from octave)\n", g.name.c_str());
    for (const auto& c : lowRegister (g))
    {
        const auto r = resonances (g, c.openness (g), lowestNote (g) * 0.6, lowestNote (g) * 6.0);
        if (r.size() < 2)
        {
            std::printf ("  %s    (fewer than 2 resonances)\n", c.holePattern (g).c_str());
            continue;
        }
        std::printf ("  %s    %7.1f Hz %-4s %+5.0f   %7.1f Hz %-4s   %+5.0f\n", c.holePattern (g).c_str(), r[0], noteName (r[0]).c_str(), centsFromNearest (r[0]),
                     r[1], noteName (r[1]).c_str(), 1200.0 * std::log2 (r[1] / r[0]) - 1200.0);
    }
}

Controls controlsFor (const Openness& open)
{
    Controls controls;
    for (int i = 0; i < kNumHoles; ++i)
        controls.openness[(size_t) i] = (float) open.holes[(size_t) i];
    controls.footOpenness = (float) open.foot;
    return controls;
}
} // namespace

// Plays a breath gesture through one fingering: the pressure is sent every 2 ms, like WARBL's frames.
// Returns the sound at `rate`.
static float vortexArg = 1.0f;
static bool geometryArgs = false;
static bool rawCrossings = false;  // raw=1: transition and glide time the unfiltered sound's zero crossings (as before 2026-11-10)
static float strouhal = 0.02f, jetQ = 0.7f, convection = 0.6f;
static bool windowLossArg = true;  // windowloss=0: the window as a lossless air mass (as before 2026-11-06)

// Test switches given on the command line (q=, windowloss=), for every model a check makes.
static void applyTestArgs (WhistleModel& model)
{
    model.testWindowLoss = windowLossArg;
    model.jetQ = jetQ;
}

static std::vector<float> playGesture (const Geometry& g, const Voicing& v, const Openness& open,
                                       const std::function<double (double)>& pressureAt, double seconds, double rate,
                                       std::vector<float>* jetLog = nullptr)
{
    WhistleModel model;
    applyTestArgs (model);
    model.jetLog = jetLog;  // Per internal sample: deflection off the edge (half-widths), jet flow, jet drive, vortex drop
    model.setGeometry (g);
    model.prepare (rate);
    model.setVoicing (v);
    model.vortexLoss = v.vortexLoss;  // As given: each mode scales it by vortex= once, when it sets up its voicing
    auto controls = controlsFor (open);
    std::vector<float> out ((size_t) (seconds * rate), 0.0f);
    const int block = (int) (rate * 0.002);
    for (int start = 0; start < (int) out.size(); start += block)
    {
        controls.mouthPressure = (float) pressureAt (start / rate);
        model.setControls (controls);
        model.render (out.data() + start, std::min (block, (int) out.size() - start));
    }
    return out;
}

// The sound below `cutoff` Hz (fourth-order Butterworth lowpass), for timing zero crossings: a rich note's own
// harmonics (a second or third harmonic within ~6 dB of the fundamental) cross zero more than once per period,
// which read as a jump to another register. With the cutoff at 1.5 x the lower note its harmonics are 10 dB and
// more down; a real jump still shows, because then the upper register is all there is.
static std::vector<float> belowCutoff (const std::vector<float>& x, double rate, double cutoff)
{
    std::vector<float> y (x);
    const double w0 = 2.0 * juce::MathConstants<double>::pi * std::min (cutoff, 0.45 * rate) / rate;
    for (const double q : { 0.5412, 1.3066 })
    {
        const double alpha = std::sin (w0) / (2.0 * q), a0 = 1.0 + alpha;
        const double b1 = (1.0 - std::cos (w0)) / a0, b0 = 0.5 * b1, a1 = -2.0 * std::cos (w0) / a0, a2 = (1.0 - alpha) / a0;
        double x1 = 0.0, x2 = 0.0, y1 = 0.0, y2 = 0.0;
        for (auto& v : y)
        {
            const double in = v, o = b0 * in + b1 * x1 + b0 * x2 - a1 * y1 - a2 * y2;
            x2 = x1; x1 = in; y2 = y1; y1 = o;
            v = (float) o;
        }
    }
    return y;
}

// RMS level (dBFS) of out[from, to).
static double levelDb (const std::vector<float>& out, size_t from, size_t to)
{
    double sum = 0.0;
    for (size_t i = from; i < to; ++i)
        sum += (double) out[i] * out[i];
    return 10.0 * std::log10 (sum / (double) std::max<size_t> (1, to - from) + 1.0e-20);
}

// wav=<prefix>: saves out as <prefix>-<name>.wav (spaces in name become underscores).
static void saveWavArg (int argc, char* argv[], const juce::String& name, const std::vector<float>& out, double rate)
{
    for (int i = 3; i < argc; ++i)
    {
        const juce::String arg (argv[i]);
        if (! arg.startsWith ("wav="))
            continue;
        const auto file = juce::File::getCurrentWorkingDirectory().getChildFile (arg.fromFirstOccurrenceOf ("=", false, false) + "-"
                                                                                  + name.replaceCharacter (' ', '_') + ".wav");
        juce::AudioBuffer<float> buffer (1, (int) out.size());
        buffer.copyFrom (0, 0, out.data(), (int) out.size());
        file.deleteFile();
        std::unique_ptr<juce::OutputStream> stream = std::make_unique<juce::FileOutputStream> (file);
        juce::WavAudioFormat wav;
        if (auto writer = wav.createWriterFor (stream, juce::AudioFormatWriterOptions().withSampleRate (rate).withNumChannels (1).withBitsPerSample (24)))
            writer->writeFromAudioSampleBuffer (buffer, 0, buffer.getNumSamples());
    }
}

// A preset by number or by part of its name (e.g. "recorder", "wide head").
static int presetArg (const char* arg)
{
    const auto text = juce::String::fromUTF8 (arg);  // Names like Löf, as the shell passes them
    if (text.containsOnly ("0123456789"))
        return juce::jlimit (0, (int) presets().size() - 1, text.getIntValue());
    for (size_t i = 0; i < presets().size(); ++i)
        if (juce::String (presets()[i].name).containsIgnoreCase (text))
            return (int) i;
    std::printf ("No preset matches \"%s\"\n", arg);
    std::exit (1);
}

using Complex = std::complex<double>;
static int stages = 2;
static float windwayMass = 1.0f, windwayFriction = 1.0f;

// noise=<0-1>: breath noise.
static void windwayNoiseArg (int argc, char* argv[], Voicing& v)
{
    for (int i = 3; i < argc; ++i)
        if (juce::String (argv[i]).startsWith ("noise="))
            v.breathNoise = juce::String (argv[i]).fromFirstOccurrenceOf ("=", false, false).getFloatValue();
}

// instrument=<file.whistle>: a saved instrument (as Export writes it) in place of the built-in preset: its geometry
// (instrumentGeometryArg, before the geometry options) and its voicing (instrumentVoicingArg, before the voicing
// options), so the options still apply on top.
static std::optional<Instrument> instrumentFileArg (int argc, char* argv[], int from)
{
    for (int i = from; i < argc; ++i)
        if (juce::String (argv[i]).startsWith ("instrument="))
        {
            const juce::File file = juce::File::getCurrentWorkingDirectory().getChildFile (juce::String (argv[i]).fromFirstOccurrenceOf ("=", false, false));
            std::string error;
            auto parsed = fromJson (file.loadFileAsString().toStdString(), error);
            if (! parsed) { std::printf ("instrument: %s\n", error.c_str()); std::exit (1); }
            return parsed;
        }
    return std::nullopt;
}
static void instrumentGeometryArg (int argc, char* argv[], int from, Geometry& g)
{
    if (const auto i = instrumentFileArg (argc, argv, from)) g = i->geometry;
}
static void instrumentVoicingArg (int argc, char* argv[], int from, Voicing& v)
{
    if (const auto i = instrumentFileArg (argc, argv, from)) v = i->voicing;
}

// The jet's voicing: st=<Strouhal> conv=<convection> noise=<0-1> gain=<jet gain> slow=<slow-jet growth> stages=<1-2>.
static void jetVoicingArgs (int argc, char* argv[], int from, Voicing& v)
{
    for (int i = from; i < argc; ++i)
    {
        const juce::String arg (argv[i]);
        const float value = arg.fromFirstOccurrenceOf ("=", false, false).getFloatValue();
        if (arg.startsWith ("st=")) v.jetStrouhal = value;
        if (arg.startsWith ("conv=")) v.jetConvection = value;
        if (arg.startsWith ("noise=")) v.breathNoise = value;
        if (arg.startsWith ("direct=")) v.directNoise = value;
        if (arg.startsWith ("gain=")) v.jetGain = value;
        if (arg.startsWith ("slow=")) v.slowJetGrowth = value;
        if (arg.startsWith ("stages=")) v.jetStages = (int) value;
        if (arg.startsWith ("spread=")) v.jetSpreading = value;
        if (arg.startsWith ("jet=")) v.jetModel = (int) value;
        if (arg.startsWith ("thin=")) v.jetThinning = value;
        if (arg.startsWith ("cutoff=")) v.jetCutoff = value;
        if (arg.startsWith ("lowre=")) v.jetLowReynolds = value;
        if (arg.startsWith ("disp=")) v.jetDispersion = value;  // Voicing::jetDispersion
        if (arg.startsWith ("flat=")) v.jetFlatAbove = value;
        if (arg.startsWith ("flattop=")) v.jetFlatTop = value;
        if (arg.startsWith ("bend=")) v.jetBend = value;
        if (arg.startsWith ("tap=")) v.fingerTap = value;
        if (arg.startsWith ("soft=")) v.fingerSoftness = value;
        if (arg.startsWith ("knock=")) v.bodyKnock = value;
        if (arg.startsWith ("gap=")) v.fingerGapDamping = value;  // Finger gap damping: 0 off, 1 physical
        if (arg.startsWith ("bodypitch=")) v.bodyPitch = value;
        if (arg.startsWith ("bodyring=")) v.bodyRing = value;
    }
}

// mass=<0-1> friction=<0-1> windway=<length mm>: try the windway's physics; edge=<mm>: the edge offset;
// vortex=<0-1.5>: the edge vortex loss.
static void windwayArgs (int argc, char* argv[], int from, Geometry& g)
{
    for (int i = from; i < argc; ++i)
    {
        const juce::String arg (argv[i]);
        const double value = arg.fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
        if (arg.startsWith ("mass=")) windwayMass = (float) value;
        if (arg.startsWith ("friction=")) windwayFriction = (float) value;
        if (arg.startsWith ("windway=")) g.windwayLength = value * 0.001;
        if (arg.startsWith ("edge=")) g.edgeOffset = value * 0.001;
        if (arg.startsWith ("wallloss=")) g.wallLoss = value;  // The bore's wall losses (1 = smooth)
        if (arg.startsWith ("vortex=")) vortexArg = (float) value;
        if (arg.startsWith ("windowloss=")) windowLossArg = value > 0.5;
        if (arg.startsWith ("q=")) jetQ = (float) value;
        if (arg.startsWith ("raw=")) rawCrossings = value > 0.5;
        // The fipple's size (mm); the instrument is retuned afterwards where it matters (analyse).
        if (arg.startsWith ("window=")) { g.windowLength = value * 0.001; geometryArgs = true; }
        if (arg.startsWith ("width=")) { g.windowWidth = value * 0.001; geometryArgs = true; }
        if (arg.startsWith ("flue=")) { g.windwayHeight = value * 0.001; geometryArgs = true; }
        if (arg.startsWith ("headd=")) { g.headDiameter = value * 0.001; geometryArgs = true; }  // With headl=: a head section, retuned
        if (arg.startsWith ("headl=")) { g.headLength = value * 0.001; geometryArgs = true; }
        if (arg.startsWith ("holeshift="))  // Move every enabled hole by this many mm (negative: towards the window)
            for (auto& h : g.holes)
                if (h.enabled) h.position += value * 0.001;
        if (arg.startsWith ("heads=")) { g.headStraightLength = value * 0.001; geometryArgs = true; }  // The head's straight part
        if (arg.startsWith ("wall=")) { g.wallThickness = value * 0.001; geometryArgs = true; }
        if (arg.startsWith ("top=")) { g.boreDiameterTop = value * 0.001; geometryArgs = true; }
        if (arg.startsWith ("foot=")) { g.boreDiameterFoot = value * 0.001; geometryArgs = true; }
        if (arg.startsWith ("wallloss=")) g.wallLoss = value;  // The bore's wall loss (1 = smooth, visco-thermal)
    }
}

static void play (const Geometry& g)
{
    constexpr double rate = 48000.0;
    const double pressures[] = { 100, 200, 400, 700, 1000, 1500, 2200 };
    std::printf ("\n%s: pitch played by the model (cents from the predicted register 1 / 2), level dBFS\n", g.name.c_str());
    std::printf ("  fingering   predicted        ");
    for (double p : pressures)
        std::printf ("%7.0f Pa      ", p);
    std::printf ("\n");

    for (const auto& c : lowRegister (g))
    {
        const auto predicted = resonances (g, c.openness (g), lowestNote (g) * 0.6, lowestNote (g) * 6.0);
        std::printf ("  %s    %6.0f/%6.0f  ", c.holePattern (g).c_str(), predicted.size() > 0 ? predicted[0] : 0.0, predicted.size() > 1 ? predicted[1] : 0.0);

        for (double pressure : pressures)
        {
            WhistleModel model;
            applyTestArgs (model);
            model.setGeometry (g);
            model.prepare (rate);
            model.jetStrouhal = strouhal;
            model.jetQ = jetQ;
            model.jetConvection = convection;
            model.jetStages = stages;
            model.windwayMass = windwayMass;
            model.windwayFriction = windwayFriction;
            auto controls = controlsFor (c.openness (g));
            // Blow up to the pressure over 40 ms, like a player, then hold.
            std::vector<float> out ((size_t) (rate * 0.6), 0.0f);
            const int block = (int) (rate * 0.002);
            for (int start = 0; start < (int) out.size(); start += block)
            {
                controls.mouthPressure = (float) (pressure * std::min (1.0, start / (rate * 0.04)));
                model.setControls (controls);
                model.render (out.data() + start, std::min (block, (int) out.size() - start));
            }

            double clarity = 0.0;
            const double f = measurePitch (out, rate, clarity);
            double rms = 0.0;
            for (size_t i = out.size() / 2; i < out.size(); ++i)
                rms += (double) out[i] * out[i];
            rms = std::sqrt (rms / (double) (out.size() / 2));
            const double db = 20.0 * std::log10 (rms + 1e-12);

            if (f <= 0.0 || clarity < 0.8 || predicted.size() < 2)
                std::printf ("    -  %5.0f     ", db);
            else
            {
                const int reg = std::abs (std::log2 (f / predicted[1])) < std::abs (std::log2 (f / predicted[0])) ? 2 : 1;
                std::printf ("%2d:%+5.0f %4.0f    ", reg, 1200.0 * std::log2 (f / predicted[(size_t) reg - 1]), db);
            }
        }
        std::printf ("\n");
    }
}

// Slide one hole from covered to open (the front holes above it covered, below it open) at a fixed pressure.
static void slide (const Geometry& g, int hole, double pressure)
{
    constexpr double rate = 48000.0;
    std::printf ("\n%s: hole %s from covered to open at %.0f Pa\n  openness   pitch\n", g.name.c_str(), kHoleNames[(size_t) hole], pressure);
    for (int step = 0; step <= 10; ++step)
    {
        WhistleModel model;
        applyTestArgs (model);
        model.setGeometry (g);
        model.prepare (rate);
        Controls controls;
        for (int i = 0; i < kNumHoles; ++i)
            controls.openness[(size_t) i] = i < hole ? 0.0f : 1.0f;  // Includes the thumb (index 0) covered.
        controls.openness[(size_t) hole] = step / 10.0f;

        std::vector<float> out ((size_t) (rate * 0.6), 0.0f);
        const int block = (int) (rate * 0.002);
        for (int start = 0; start < (int) out.size(); start += block)
        {
            controls.mouthPressure = (float) (pressure * std::min (1.0, start / (rate * 0.04)));
            model.setControls (controls);
            model.render (out.data() + start, std::min (block, (int) out.size() - start));
        }
        double clarity = 0.0;
        const double f = measurePitch (out, rate, clarity);
        std::printf ("  %4.1f       %s\n", step / 10.0, f > 0.0 && clarity > 0.8 ? (juce::String (f, 1) + " Hz  " + noteName (f) + juce::String (juce::roundToInt (centsFromNearest (f))).paddedLeft (' ', 5)).toRawUTF8() : "-");
    }
}

// Run the model at one fingering and pressure; returns the played frequency (0 if no clear pitch).
static double playOnce (const Geometry& g, const Openness& open, double pressure)
{
    constexpr double rate = 48000.0;
    WhistleModel model;
    applyTestArgs (model);
    model.setGeometry (g);
    model.prepare (rate);
    model.jetStrouhal = strouhal;
    model.jetQ = jetQ;
    model.jetConvection = convection;
    model.jetStages = stages;
    model.windwayMass = windwayMass;
    model.windwayFriction = windwayFriction;

    auto controls = controlsFor (open);

    std::vector<float> out ((size_t) (rate * 0.6), 0.0f);
    const int block = (int) (rate * 0.002);
    for (int start = 0; start < (int) out.size(); start += block)
    {
        controls.mouthPressure = (float) (pressure * std::min (1.0, start / (rate * 0.04)));
        model.setControls (controls);
        model.render (out.data() + start, std::min (block, (int) out.size() - start));
    }
    double clarity = 0.0;
    const double f = measurePitch (out, rate, clarity);
    return clarity > 0.8 ? f : 0.0;
}

// For each chart fingering: the resonance the geometry predicts in that note's register, and the pressures at
// which the model plays that note, with its pitch at the lowest and highest of those pressures.
static void chart (const Geometry& g)
{
    const double lowest = lowestNote (g);
    std::printf ("\n%s\n  note      fingering  predicted (geometry)   model plays it at    pitch at lowest / highest\n", g.name.c_str());

    for (const auto& c : chartFor (g.chart))
    {
        const auto open = c.openness (g);
        const double target = targetHz (g, c, lowest);
        const double cents = predictedCents (g, c, lowest);

        std::vector<std::pair<double, double>> hits;  // Pressure, cents from target
        for (double pressure = 200.0; pressure <= 5000.0; pressure += 100.0)
        {
            const double f = playOnce (g, open, pressure);
            if (f > 0.0 && std::abs (1200.0 * std::log2 (f / target)) < 150.0)
                hits.push_back ({ pressure, 1200.0 * std::log2 (f / target) });
        }

        std::printf ("  %-8s  %s     %+5.0f c               ", c.name, c.holePattern (g).c_str(), cents);
        if (hits.empty())
            std::printf ("never\n");
        else
            std::printf ("%4.0f-%4.0f Pa        %+5.0f / %+5.0f c\n", hits.front().first, hits.back().first, hits.front().second, hits.back().second);
    }
}

// Effect of a narrower head section on tuning: for each head shape the whistle is retuned (holes and bore),
// then the second register's octave and the vented high D are reported per note.
static void head (const Geometry& base)
{
    const double lowest = lowestNote (base);
    std::printf ("\n%s: head section effect (whistle retuned for each), second register vs. octave in cents\n", base.name.c_str());
    std::printf ("  head            ");
    for (const auto& c : chartFor (base.chart))
        if (c.reg == 2)
            std::printf ("%-9s", c.name + 5);
    std::printf ("  bore length\n");

    const double diameters[] = { 0.012, 0.0105, 0.009, 0.0075 };
    const double lengths[] = { 0.03, 0.06, 0.10 };
    for (double length : lengths)
    {
        for (double diameter : diameters)
        {
            auto g = base;
            g.headLength = diameter < base.boreDiameterTop ? length : 0.0;
            g.headDiameter = diameter;
            if (diameter >= base.boreDiameterTop && length > lengths[0])
                continue;  // No head: show once.
            const bool ok = tuneToScale (g, lowest, true);
            if (g.headLength == 0.0)
                std::printf ("  none            ");
            else
                std::printf ("  %3.0f mm, %4.1f mm", length * 1000.0, diameter * 1000.0);
            for (const auto& c : chartFor (g.chart))
                if (c.reg == 2)
                    std::printf ("%+5.0f    ", predictedCents (g, c, lowest));
            std::printf ("  %.1f mm%s\n", g.boreLength * 1000.0, ok ? "" : "  (tuning didn't converge)");
        }
    }
}

int main (int argc, char* argv[])
{
    const juce::String mode = argc > 1 ? argv[1] : "table";

    if (mode == "temperaments")  // temperaments [toward=0-1]: offsets (cents from equal) by degree, and the D/G/Em/Bm chords' errors
    {
        double toward = 0.0;
        for (int i = 2; i < argc; ++i)
            if (juce::String (argv[i]).startsWith ("toward="))
                toward = juce::String (argv[i]).fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
        TuningGoal goal;
        goal.keys = {};
        goal.keys[0] = goal.keys[5] = 1.0;                                            // D, G (on a D whistle)
        goal.keys[TuningGoal::kMinor + 2] = goal.keys[TuningGoal::kMinor + 9] = 1.0;  // Em, Bm
        goal.towardEqual = toward;
        static const char* names[] = { "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B", "C", "C#" };
        std::printf ("Degrees on a D whistle; chords: third and fifth from pure (c)\n           ");
        for (auto* n : names)
            std::printf ("%5s", n);
        std::printf ("   D maj        G maj        A maj        Em           Bm         rms\n");
        for (auto t : { Temperament::equal, Temperament::meantone, Temperament::just, Temperament::bestForKeys, Temperament::harjedalSwedish,
                        Temperament::harjedalEnglish })
        {
            goal.temperament = t;
            const auto o = temperamentCents (goal);
            static const char* labels[] = { "equal", "meantone", "just", "best", "harj. (sv)", "harj. (en)", "custom" };
            std::printf ("%-10s ", labels[(int) t]);
            for (double v : o)
                std::printf ("%+5.0f", v);
            double sum = 0.0;
            int count = 0;
            for (const auto& [root, minor] : { std::pair { 0, false }, std::pair { 5, false }, std::pair { 7, false }, std::pair { 2, true }, std::pair { 9, true } })
            {
                auto at = [&] (int d) { return o[(size_t) (d % 12)]; };
                const double third = (minor ? 300.0 : 400.0) + at (root + (minor ? 3 : 4)) - at (root) - (minor ? 315.641 : 386.314);
                const double fifth = 700.0 + at (root + 7) - at (root) - 701.955;
                std::printf ("   %+4.0f %+4.0f  ", third, fifth);
                sum += third * third + fifth * fifth;
                count += 2;
            }
            std::printf (" %5.1f\n", std::sqrt (sum / count));
        }
        return 0;
    }

    if (mode == "played" || mode == "playtune")  // played [preset]: each note's pitch at the middle of its pressures; playtune: tune to that
    {
        // A preset, or a .whistle file (e.g. one of the player's presets).
        const juce::File file (juce::File::getCurrentWorkingDirectory().getChildFile (argc > 2 ? argv[2] : ""));
        std::optional<Instrument> loaded;
        if (argc > 2 && juce::String (argv[2]).endsWith (".whistle"))
        {
            std::string error;
            loaded = fromJson (file.loadFileAsString().toStdString(), error);
            if (! loaded)
            {
                std::printf ("Can't load %s: %s\n", argv[2], error.c_str());
                return 1;
            }
        }
        const auto index = (size_t) (argc > 2 && ! loaded ? presetArg (argv[2]) : 0);
        auto g = loaded ? loaded->geometry : presets()[index];
        auto voicing = loaded ? loaded->voicing : presetVoicing (index);
        windwayArgs (argc, argv, 3, g);
        jetVoicingArgs (argc, argv, 3, voicing);
        for (int i = 3; i < argc; ++i)
        {
            const juce::String arg (argv[i]);
            const double value = arg.fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
            if (arg.startsWith ("wallloss=")) g.wallLoss = value;
            if (arg.startsWith ("lowpos=")) g.tuning.breathPosition[0] = value;   // Where in each note's breath range (0-1)
            if (arg.startsWith ("highpos=")) g.tuning.breathPosition[1] = value;  // ...for the upper octaves
        }
        int passes = 3;
        bool shapeHead = true;  // head=0: holes and bore length only
        bool cross = true;      // cross=0: hole sizes left (as the app's hole-size option off)
        for (int i = 3; i < argc; ++i)
        {
            const juce::String arg (argv[i]);
            if (arg.startsWith ("passes="))
                passes = arg.fromFirstOccurrenceOf ("=", false, false).getIntValue();
            if (arg == "head=0")
                shapeHead = false;
            if (arg == "cross=0")
                cross = false;
            if (arg == "chart=recorder" || arg == "chart=whistle")  // As choosing the chart in the app
                std::printf ("Chart changed: %s\n", setChart (g, arg.endsWith ("recorder") ? FingeringChart::baroqueRecorder
                                                                                            : FingeringChart::whistle).c_str());
        }
        double lowest = lowestNote (g);
        for (int i = 3; i < argc; ++i)  // lowest=<Hz>: another key
            if (juce::String (argv[i]).startsWith ("lowest="))
                lowest = juce::String (argv[i]).fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
        auto report = [&] (const Geometry& geometry, const std::vector<PlayedNote>& notes, const char* title)
        {
            std::printf ("\n%s, %s: played at the middle of each note's pressures\n  note      fingering  resonance   sounds at      played at     played   pull\n",
                         geometry.name.c_str(), title);
            for (const auto& n : notes)
            {
                const auto& c = chartFor (geometry.chart)[n.chartIndex];
                if (! n.sounds)
                {
                    std::printf ("  %-8s  %s   %+5.0f c    (doesn't sound as this note)\n", c.name, c.holePattern (geometry).c_str(), n.resonance);
                    continue;
                }
                std::printf ("  %-8s  %s   %+5.0f c    %4.0f-%4.0f Pa   %5.0f Pa   %+5.0f c  %+5.0f c\n", c.name, c.holePattern (geometry).c_str(), n.resonance,
                             n.lowPa, n.highPa, n.pressure, n.cents, n.cents - n.resonance);
            }
            std::printf ("  played %.1f c rms (weighted as the tuner), resonances %.1f c rms\n", playedRms (geometry, notes), tuningError (geometry, lowest).rms);
        };
        report (g, measurePlayed (g, voicing, lowest), "as it is");
        if (mode == "playtune")
        {
            std::vector<PlayedNote> notes;
            if (! tuneToPlayed (g, voicing, lowest, cross, shapeHead, passes, &notes))
            {
                std::printf ("The tuner didn't converge\n");
                return 1;
            }
            report (g, notes, "tuned to the played pitch");
            std::printf ("  code: length %.5f, head %.4f long, %.5f diameter at the window, straight %.4f\n    { {", g.boreLength, g.headLength,
                         g.headDiameter, g.headStraightLength);
            for (const auto& h : g.holes)
                std::printf (" { %s, %.5f, %.5f },", h.enabled ? "true" : "false", h.position, h.diameter);
            std::printf (" } }\n");
        }
        return 0;
    }

    if (mode == "chart" || mode == "chartc")  // chart [preset]; chartc retunes with the cross-fingered C natural first
    {
        const int index = argc > 2 ? presetArg (argv[2]) : 0;
        auto g = presets()[(size_t) juce::jlimit (0, (int) presets().size() - 1, index)];
        strouhal = presetVoicing ((size_t) index).jetStrouhal;
        convection = presetVoicing ((size_t) index).jetConvection;
        for (int i = 3; i < argc; ++i)  // headlength=<mm> headdiameter=<mm>: add a head section and retune; st=, conv=: jet
        {
            const juce::String arg (argv[i]);
            const double value = arg.fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
            if (arg.startsWith ("headlength=")) g.headLength = value * 0.001;
            if (arg.startsWith ("headdiameter=")) g.headDiameter = value * 0.001;
            if (arg.startsWith ("st=")) strouhal = (float) value;
            if (arg.startsWith ("conv=")) convection = (float) value;
            if (arg.startsWith ("h=")) g.windwayHeight = value * 0.001;
            if (arg.startsWith ("stages=")) stages = (int) value;
        }
        stages = presetVoicing ((size_t) index).jetStages;
        for (int i = 3; i < argc; ++i)
            if (juce::String (argv[i]).startsWith ("stages="))
                stages = juce::String (argv[i]).fromFirstOccurrenceOf ("=", false, false).getIntValue();
        windwayArgs (argc, argv, 3, g);
        bool retune = true;  // retune=0: play the instrument as it is (a measured one's own holes)
        for (int i = 3; i < argc; ++i)
            if (juce::String (argv[i]) == "retune=0")
                retune = false;
        if (g.headLength > 0.0 && retune)
        {
            const bool ok = tuneToScale (g, lowestNote (g), true);
            std::printf ("Head section %.0f mm long (%.0f mm straight), %.1f mm at the window; retuned: %s, bore %.1f mm\n", g.headLength * 1000.0,
                         g.headStraightLength * 1000.0, g.headDiameter * 1000.0, ok ? "ok" : "closest possible", g.boreLength * 1000.0);
        }
        if (mode == "chartc")
        {
            const bool ok = tuneToScale (g, lowestNote (g), true);
            std::printf ("Retuned with C natural: %s, L1 diameter %.2f mm at %.1f mm\n", ok ? "ok" : "closest possible",
                         g.holes[0].diameter * 1000.0, g.holes[0].position * 1000.0);
        }
        chart (g);
        return 0;
    }

    if (mode == "transition")  // transition [preset] [p=<Pa>]: how fast the pitch moves when one hole opens or closes at once
    {
        const auto index = (size_t) (argc > 2 ? presetArg (argv[2]) : 0);
        auto g = presets()[index];
        instrumentGeometryArg (argc, argv, 3, g);
        windwayArgs (argc, argv, 3, g);
        auto voicing = presetVoicing (index);
        instrumentVoicingArg (argc, argv, 3, voicing);
        jetVoicingArgs (argc, argv, 3, voicing);
        voicing.breathNoise = 0.0f;
        voicing.vortexLoss *= vortexArg;
        double pressure = 600.0;
        for (int i = 3; i < argc; ++i)
            if (juce::String (argv[i]).startsWith ("p="))
                pressure = juce::String (argv[i]).fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
        int changes = 0, jumps = 0, stuck = 0;
        std::vector<double> settleTimes;
        std::printf ("%s at %.0f Pa: one hole switched within one 2 ms sensor frame. Pitch (from zero crossings, cents\n"
                     "relative to the new note) in the 5 ms steps after the change, and when it stays within 10 cents.\n\n",
                     g.name.c_str(), pressure);
        constexpr double rate = 48000.0;
        const auto low = lowRegister (g);
        for (size_t k = 0; k + 1 < low.size(); ++k)
        {
            for (int direction = 0; direction < 2; ++direction)
            {
                const auto& from = low[k + (size_t) direction];
                const auto& to = low[k + 1 - (size_t) direction];
                const auto a = from.openness (g), b = to.openness (g);
                auto pressureAt = [=] (double) { return pressure; };
                // Fingering changes at 0.4 s.
                WhistleModel model;
                applyTestArgs (model);
                model.setGeometry (g);
                model.prepare (rate);
                model.setVoicing (voicing);
                std::vector<float> out ((size_t) (0.6 * rate), 0.0f);
                const int block = (int) (rate * 0.002);
                for (int start = 0; start < (int) out.size(); start += block)
                {
                    auto controls = controlsFor (start / rate < 0.4 ? a : b);
                    controls.mouthPressure = (float) pressureAt (start / rate);
                    model.setControls (controls);
                    model.render (out.data() + start, std::min (block, (int) out.size() - start));
                }
                // Final pitch from the last 0.1 s; then periods between upward zero crossings after the change.
                double clarity = 0.0;
                const double final = measurePitch (out, rate, clarity);
                if (final <= 0.0)
                {
                    std::printf ("  %-5s -> %-5s  (no clear note)\n", from.name, to.name);
                    continue;
                }
                std::vector<std::pair<double, double>> crossings;  // time, period
                double last = -1.0;
                const double lowerNote = lowestNote (g) * std::pow (2.0, std::min (from.semitones, to.semitones) / 12.0);
                const auto band = rawCrossings ? out : belowCutoff (out, rate, 1.5 * lowerNote);
                for (size_t i = (size_t) (0.39 * rate); i + 1 < band.size(); ++i)
                    if (band[i] < 0.0f && band[i + 1] >= 0.0f)
                    {
                        const double t = (double) i / rate + band[i] / (band[i] - band[i + 1]) / rate;
                        if (last > 0.0)
                            crossings.push_back ({ t, t - last });
                        last = t;
                    }
                std::printf ("  %-5s -> %-5s ", from.name, to.name);
                ++changes;
                const double expected = lowestNote (g) * std::pow (2.0, to.semitones / 12.0);
                if (std::abs (1200.0 * std::log2 (final / expected)) > 300.0)
                    ++stuck;
                bool jumped = false;
                double settled = 0.0;
                for (auto it = crossings.rbegin(); it != crossings.rend(); ++it)
                    if (std::abs (1200.0 * std::log2 (1.0 / it->second / final)) > 10.0)
                    {
                        settled = it->first - 0.4;
                        break;
                    }
                for (double t = 0.0; t <= 0.04; t += 0.005)
                {
                    double sum = 0.0;
                    int count = 0;
                    for (const auto& c : crossings)
                        if (c.first >= 0.4 + t && c.first < 0.4 + t + 0.005)
                        {
                            sum += c.second;
                            ++count;
                        }
                    if (count > 0)
                    {
                        const double cents = 1200.0 * std::log2 (count / sum / final);
                        jumped = jumped || (t >= 0.005 && std::abs (cents) > 500.0);
                        std::printf (" %+5.0f", cents);
                    }
                    else
                        std::printf ("     .");
                }
                jumps += jumped ? 1 : 0;
                settleTimes.push_back (settled * 1000.0);
                std::printf ("   settled after %.0f ms\n", settled * 1000.0);
            }
        }
        std::sort (settleTimes.begin(), settleTimes.end());
        std::printf ("\nSummary: %d changes, %d jump to another register on the way (> 500 c after 5 ms), %d end in the wrong one; "
                     "settling median %.0f ms, worst %.0f ms\n", changes, jumps, stuck,
                     settleTimes.empty() ? 0.0 : settleTimes[settleTimes.size() / 2], settleTimes.empty() ? 0.0 : settleTimes.back());
        return 0;
    }

    if (mode == "fit")  // fit: for every preset and key, whether the tuner succeeds with fixed hole sizes, and with resizing
    {
        static const char* keys[] = { "C", "C#", "D", "Eb", "E", "F", "F#", "G", "G#", "A", "Bb", "B" };
        std::printf ("Tuning each preset to each key (its own octave): '+' tunes with its hole sizes, 'r' only with resizing,\n"
                     "'-' not at all.\n\n");
        for (size_t p = 0; p < presets().size(); ++p)
        {
            const auto& base = presets()[p];
            const int baseMidi = (int) std::lround (69.0 + 12.0 * std::log2 (lowestNote (base) / 440.0));
            std::printf ("  %-48s", base.name.c_str());
            for (int k = 0; k < 12; ++k)
            {
                // The key closest to the preset's own (within half an octave up or down).
                int midi = baseMidi - (baseMidi % 12) + k;
                if (midi - baseMidi > 6) midi -= 12;
                if (baseMidi - midi > 6) midi += 12;
                const double hz = 440.0 * std::pow (2.0, (midi - 69) / 12.0);
                auto g = base;
                if (tuneToScale (g, hz))
                {
                    std::printf (" %s+", keys[k]);
                    continue;
                }
                g = base;
                const bool ok = tuneToScale (g, hz, false, true);
                std::printf (" %s%s", keys[k], ok ? "r" : "-");
            }
            std::printf ("\n");
        }
        return 0;
    }

    if (mode == "rates")  // rates [preset] [p=<Pa>]: one note at several sample rates: harmonics and what lies between them
    {
        const auto index = (size_t) (argc > 2 ? presetArg (argv[2]) : 0);
        const auto& g = presets()[index];
        auto voicing = presetVoicing (index);
        voicing.breathNoise = 0.0f;  // Only the tone: anything between its harmonics is then aliasing or other artefacts
        double pressure = 700.0;
        for (int i = 3; i < argc; ++i)
            if (juce::String (argv[i]).startsWith ("p="))
                pressure = juce::String (argv[i]).fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
        std::printf ("%s at %.0f Pa, breath noise off. Per host rate: pitch, harmonics 1-12 (dB re the fundamental), and the\n"
                     "energy between the harmonics up to 20 kHz relative to the tone (aliasing, inharmonic artefacts).\n\n", g.name.c_str(), pressure);
        for (const char* pattern : { "xxxxxx", "xxoooo", "xooooo" })
        {
            ChartFingering c { "", pattern, 0.0, 1 };
            std::printf ("  %s\n", c.holePattern (g).c_str());
            for (double rate : { 44100.0, 48000.0, 96000.0 })
            {
                WhistleModel model;
                applyTestArgs (model);
                model.setGeometry (g);
                model.prepare (rate);
                model.setVoicing (voicing);
                auto controls = controlsFor (c.openness (g));
                std::vector<float> out ((size_t) (0.8 * rate), 0.0f);
                const int block = (int) (rate * 0.002);
                for (int start = 0; start < (int) out.size(); start += block)
                {
                    controls.mouthPressure = (float) (pressure * std::min (1.0, start / (rate * 0.04)));
                    model.setControls (controls);
                    model.render (out.data() + start, std::min (block, (int) out.size() - start));
                }
                double clarity = 0.0;
                const double f0 = measurePitch (out, rate, clarity);
                // Spectrum of the last 2^14 samples (Hann), as power per bin.
                constexpr int order = 14, n = 1 << order;
                juce::dsp::FFT fft (order);
                std::vector<float> buffer (2 * n, 0.0f);
                for (int i = 0; i < n; ++i)
                    buffer[(size_t) i] = out[out.size() - n + (size_t) i] * (float) (0.5 - 0.5 * std::cos (2.0 * juce::MathConstants<double>::pi * i / n));
                fft.performFrequencyOnlyForwardTransform (buffer.data());
                const double binHz = rate / n;
                double tone = 0.0, between = 0.0;
                std::vector<double> harmonics (13, 0.0);
                for (int b = 1; b < n / 2 && b * binHz < 20000.0; ++b)
                {
                    const double hz = b * binHz, power = (double) buffer[(size_t) b] * buffer[(size_t) b];
                    const double k = f0 > 0.0 ? hz / f0 : 0.0;
                    if (f0 > 0.0 && std::abs (k - std::round (k)) * f0 < 4.0 * binHz)
                    {
                        tone += power;
                        const int h = (int) std::round (k);
                        if (h >= 1 && h <= 12)
                            harmonics[(size_t) h] += power;
                    }
                    else
                        between += power;
                }
                std::printf ("    %6.1f kHz  %7.1f Hz ", rate / 1000.0, f0);
                for (int h = 2; h <= 12; ++h)
                    std::printf (" %+4.0f", 10.0 * std::log10 (harmonics[(size_t) h] / (harmonics[1] + 1e-30) + 1e-12));
                std::printf ("   between %+5.0f dB\n", 10.0 * std::log10 (between / (tone + 1e-30) + 1e-12));
            }
        }
        return 0;
    }

    if (mode == "chiff")  // chiff [preset] [p=<Pa>] [wav=<prefix>]: breath noise against tone in the first 60 ms of an attack
    {
        const auto index = (size_t) (argc > 2 ? presetArg (argv[2]) : 0);
        const auto& g = presets()[index];
        double pressure = 700.0;
        for (int i = 3; i < argc; ++i)
            if (juce::String (argv[i]).startsWith ("p="))
                pressure = juce::String (argv[i]).fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
        std::printf ("%s, low G at %.0f Pa: the breath noise (sound with noise minus sound without) against the tone,\n"
                     "in 5 ms windows after a tongued attack (2 ms) and after a slow swell (300 ms), for several\n"
                     "Attack chiff settings. dB relative to the steady tone. After ~25 ms the 'noise' is mostly tone: the noise\n"
                     "seeds the oscillation, so the noisy sound's tone builds up sooner than the clean one's.\n\n", g.name.c_str(), pressure);
        constexpr double rate = 48000.0;
        const auto open = ChartFingering { "G", "xxxooo", 7.0, 1 }.openness (g);
        auto render = [&] (float noise, float chiffAmount, double rise, double seconds)
        {
            auto v = presetVoicing (index);
            v.vortexLoss *= vortexArg;
            v.breathNoise = noise;
            v.attackChiff = chiffAmount;
            return playGesture (g, v, open, [=] (double t) { return pressure * std::min (1.0, t / rise); }, seconds, rate);
        };
        for (double rise : { 0.002, 0.3 })
        {
            const double start = rise > 0.1 ? 0.15 : 0.0;  // Where to look: the onset, or the middle of the swell
            std::printf ("  %s\n  chiff     ", rise < 0.1 ? "tongued attack (noise, then tone, per 5 ms window)" : "slow swell");
            for (double t = 0.0; t < 0.06; t += 0.005)
                std::printf (" %3.0fms ", (start + t) * 1000.0);
            std::printf ("\n");
            const auto clean = render (0.0f, 0.0f, rise, 0.6);
            // The steady level with the breath noise (near the threshold the clean tone may never start).
            const auto reference = render (presetVoicing (index).breathNoise, 0.0f, rise, 0.6);
            const double steady = levelDb (reference, (size_t) (0.5 * rate), (size_t) (0.6 * rate));
            for (float chiffAmount : { 0.0f, 3.0f, 6.0f })
            {
                const auto noisy = render (presetVoicing (index).breathNoise, chiffAmount, rise, 0.6);
                std::vector<float> noise (noisy.size());
                for (size_t i = 0; i < noise.size(); ++i)
                    noise[i] = noisy[i] - clean[i];
                std::printf ("  %4.1f noise", chiffAmount);
                for (double t = 0.0; t < 0.06; t += 0.005)
                    std::printf (" %+5.0f ", levelDb (noise, (size_t) ((start + t) * rate), (size_t) ((start + t + 0.005) * rate)) - steady);
                std::printf ("\n       tone ");
                for (double t = 0.0; t < 0.06; t += 0.005)
                    std::printf (" %+5.0f ", levelDb (clean, (size_t) ((start + t) * rate), (size_t) ((start + t + 0.005) * rate)) - steady);
                std::printf ("\n");
            }
        }

        // Tongued phrases to listen to: four notes, 250 ms each with 40 ms gaps, per chiff setting.
        for (float chiffAmount : { 0.0f, 3.0f, 6.0f })
        {
            auto v = presetVoicing (index);
            v.vortexLoss *= vortexArg;
            v.attackChiff = chiffAmount;
            std::vector<float> phrase;
            for (const char* pattern : { "xxxxxx", "xxxooo", "xxoooo", "xxxxoo" })
            {
                const auto o = ChartFingering { "", pattern, 0.0, 1 }.openness (g);
                const auto note = playGesture (g, v, o, [=] (double t) { return t < 0.25 ? pressure * std::min (1.0, t / 0.002) : 0.0; }, 0.29, rate);
                phrase.insert (phrase.end(), note.begin(), note.end());
            }
            saveWavArg (argc, argv, "chiff" + juce::String (chiffAmount, 0), phrase, rate);
        }
        return 0;
    }

    if (mode == "exportpresets")  // exportpresets <dir> [all]: each preset as a .whistle file (all: the L2-R4 copies too)
    {
        if (argc < 3)
        {
            std::printf ("exportpresets <dir> [all]\n");
            return 1;
        }
        const juce::File dir (juce::File::getCurrentWorkingDirectory().getChildFile (argv[2]));
        dir.createDirectory();
        const bool all = argc > 3 && juce::String (argv[3]) == "all";
        int number = 0;
        for (size_t i = 0; i < presets().size(); ++i)
        {
            Instrument instrument { presets()[i], presetVoicing (i) };
            auto& name = instrument.geometry.name;
            if (! all)
            {
                if (name.ends_with (", holes L2-R4"))
                    continue;  // Made from the L1-R3 one when the presets load
                name = juce::String (name).upToLastOccurrenceOf (", holes L1-R3", false, false).toStdString();
            }
            const auto file = dir.getChildFile (juce::String (++number).paddedLeft ('0', 2) + " " + juce::File::createLegalFileName (name) + ".whistle");
            file.replaceWithText (toJson (instrument), false, false, "\n");
            std::printf ("%s\n", file.getFileName().toRawUTF8());
        }
        return 0;
    }

    if (mode == "realpitch")  // realpitch [preset] [wallloss=x] [voicing options]: the model's pitch at the real Golden's breath, against it
    {
        // Each note at the mouth pressure the player blew the real Golden at in its scale (Golden-pressure-2-notes, the
        // medians of each note's runs), and the pitch it played there, in cents from the tube resonance (which the
        // finger taps confirm). And the pitch's rise from 0.7 x to 1.4 x that breath (real whistle: about 12-37 c over
        // a note's whole range).
        struct Real { const char* note; double pa, cents; };
        static constexpr Real real[] = { { "D", 236, -1 },  { "E", 328, -3 },  { "F#", 398, 2 },   { "G", 407, -13 },
                                         { "A", 507, -17 }, { "B", 606, -14 }, { "C#", 644, -17 }, { "high D", 722, -8 },
                                         { "high E", 880, 2 }, { "high F#", 975, -4 } };
        const auto index = (size_t) (argc > 2 ? presetArg (argv[2]) : 0);
        auto g = presets()[index];
        auto voicing = presetVoicing (index);
        windwayArgs (argc, argv, 3, g);
        jetVoicingArgs (argc, argv, 3, voicing);
        voicing.vortexLoss *= vortexArg;
        for (int i = 3; i < argc; ++i)
            if (juce::String (argv[i]).startsWith ("wallloss="))
                g.wallLoss = juce::String (argv[i]).fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
        auto pitchAt = [&] (const ChartFingering& c, double pa)
        {
            const double rate = 48000.0;
            const auto out = playGesture (g, voicing, c.openness (g), [pa] (double t) { return pa * std::min (1.0, t / 0.04); }, 0.4, rate);
            double clarity = 0.0;
            const double hz = measurePitch (out, rate, clarity);
            return clarity > 0.8 ? hz : 0.0;
        };
        std::printf ("%s\n  note      Pa   real  model  model-real   rise 0.7-1.4x\n", g.name.c_str());
        double sum = 0.0, riseSum = 0.0;
        int n = 0, silent = 0, rises = 0;
        for (const auto& r : real)
        {
            const ChartFingering* c = nullptr;
            for (const auto& f : chartFor (g.chart))
                if (std::string (f.name) == r.note && f.counts) { c = &f; break; }
            if (c == nullptr) continue;
            const auto res = resonances (g, c->openness (g), 100.0, 6000.0);
            const double tube = res.size() >= (size_t) c->reg ? res[(size_t) c->reg - 1] : 0.0;
            const double hz = pitchAt (*c, r.pa), lo = pitchAt (*c, 0.7 * r.pa), hi = pitchAt (*c, 1.4 * r.pa);
            auto cents = [&] (double f) { return f > 0.0 ? 1200.0 * std::log2 (f / tube) : std::nan (""); };
            const double m = cents (hz);
            // Only the right register counts (within 300 c of the tube resonance).
            if (! std::isfinite (m) || std::abs (m) > 300.0)
            {
                std::printf ("  %-8s %4.0f  %+4.0f   (wrong register or silent)\n", r.note, r.pa, r.cents);
                ++silent;
                continue;
            }
            const double rise = std::isfinite (cents (lo)) && std::isfinite (cents (hi)) && std::abs (cents (lo)) < 300 && std::abs (cents (hi)) < 300
                                  ? cents (hi) - cents (lo) : std::nan ("");
            std::printf ("  %-8s %4.0f  %+4.0f  %+5.0f   %+5.0f        %5.0f\n", r.note, r.pa, r.cents, m, m - r.cents, rise);
            sum += (m - r.cents) * (m - r.cents);
            if (std::isfinite (rise)) { riseSum += rise; ++rises; }
            ++n;
        }
        std::printf ("  rms model-real %.1f c over %d notes; %d silent or in the wrong register; mean rise %.0f c\n",
                     std::sqrt (sum / std::max (1, n)), n, silent, riseSum / std::max (1, rises));
        return 0;
    }

    if (mode == "swell")  // swell <file.wav|model:<note>> <preset> [pressure=<WhistleSim .csv>] [min=<s>] [track] [voicing options]: brightness against breath, recorded swells and the model's
    {
        // A swell: one note blown from as soft as it speaks to just before it breaks. The recording has no pressure,
        // so both are compared by level below the swell's loudest point; the model's pressure is shown alongside, and
        // the pitch (which rises with breath) for matching the two by breath.
        if (argc < 4)
        {
            std::printf ("swell <file.wav> <preset> [voicing options]   (or model:<note> instead of the file, e.g. model:G5)\n");
            return 1;
        }
        const auto index = (size_t) presetArg (argv[3]);
        auto g = presets()[index];
        auto voicing = presetVoicing (index);
        instrumentGeometryArg (argc, argv, 4, g);
        instrumentVoicingArg (argc, argv, 4, voicing);
        windwayArgs (argc, argv, 4, g);
        jetVoicingArgs (argc, argv, 4, voicing);
        voicing.vortexLoss *= vortexArg;
        const double lowest = lowestNote (g);

        struct Frame { double t = 0.0, level = -200.0, hz = 0.0, pressure = 0.0; std::array<double, 11> h {}; };

        // One frame's spectrum (Hann, ~85 ms) and, if a note near `target` sounds, its pitch and harmonics.
        auto analyseFrames = [] (const std::vector<float>& x, double rate, double target, const std::vector<double>* pressure)
        {
            int order = 10;
            while ((1 << order) < (int) (0.085 * rate))
                ++order;
            const size_t n = (size_t) 1 << order, hop = (size_t) (0.02 * rate);
            juce::dsp::FFT fft (order);
            std::vector<float> buffer (2 * n);
            std::vector<Frame> frames;
            const double binHz = rate / (double) n;
            for (size_t start = 0; start + n <= x.size(); start += hop)
            {
                double energy = 0.0;
                std::fill (buffer.begin(), buffer.end(), 0.0f);
                for (size_t k = 0; k < n; ++k)
                {
                    energy += (double) x[start + k] * x[start + k];
                    buffer[k] = x[start + k] * (float) (0.5 - 0.5 * std::cos (2.0 * juce::MathConstants<double>::pi * (double) k / (double) n));
                }
                fft.performFrequencyOnlyForwardTransform (buffer.data());
                auto peak = [&] (double hz, double cents, double* at = nullptr)
                {
                    const double r = std::pow (2.0, cents / 1200.0);
                    const int lo = std::max (1, (int) (hz / r / binHz)), hi = std::min ((int) n / 2 - 2, (int) (hz * r / binHz) + 1);
                    int best = lo;
                    for (int b = lo; b <= hi; ++b)
                        if (buffer[(size_t) b] > buffer[(size_t) best]) best = b;
                    if (at != nullptr)
                    {
                        const double a = buffer[(size_t) best - 1], m = buffer[(size_t) best], c = buffer[(size_t) best + 1];
                        const double den = a - 2.0 * m + c;
                        *at = ((double) best + (den < 0.0 ? 0.5 * (a - c) / den : 0.0)) * binHz;
                    }
                    return 20.0 * std::log10 (buffer[(size_t) best] + 1.0e-12);
                };
                Frame f;
                f.t = (double) (start + n / 2) / rate;
                f.level = 10.0 * std::log10 (energy / (double) n + 1.0e-20);
                if (pressure != nullptr)
                    f.pressure = (*pressure)[std::min (pressure->size() - 1, start + n / 2)];
                double hz = 0.0;
                const double h1 = peak (target, 150.0, &hz);
                // The note, not another register: its fundamental clearly above an octave below, and above the octave.
                // And a tone, not the airy sound below the threshold (the breath noise ringing the bore's resonance):
                // the spectrum halfway between the first harmonics at least 25 dB below the fundamental.
                auto between = [&]
                {
                    std::vector<double> m;
                    for (int k = 1; k <= 4; ++k)
                        m.push_back (peak ((k + 0.5) * hz, 8.0));
                    std::sort (m.begin(), m.end());
                    return 0.5 * (m[1] + m[2]);
                };
                if (hz > 0.0 && h1 > peak (hz * 0.5, 40.0) + 12.0 && h1 > peak (hz * 2.0, 40.0) + 3.0 && h1 > peak (hz * 1.5, 40.0) + 6.0
                    && h1 > between() + 25.0)
                {
                    f.hz = hz;
                    for (int k = 1; k <= 10; ++k)
                        f.h[(size_t) k] = k * hz < 0.45 * rate ? peak (k * hz, 25.0) - h1 : -120.0;
                }
                frames.push_back (f);
            }
            return frames;
        };

        // The chart fingering for a note (any register; a second-octave note plays its fingering's second register).
        auto fingeringFor = [&] (double hz) -> const ChartFingering*
        {
            const ChartFingering* best = nullptr;
            double bestCents = 1.0e9;
            for (const auto& c : chartFor (g.chart))
            {
                const double cents = std::abs (1200.0 * std::log2 (hz / (lowest * std::pow (2.0, c.semitones / 12.0))));
                if (cents < bestCents) { bestCents = cents; best = &c; }
            }
            return bestCents < 60.0 ? best : nullptr;
        };

        // The model's swell: breath rising evenly in dB from 40 Pa to 6 kPa over 10 s.
        auto modelSwell = [&] (const ChartFingering& c, std::vector<double>& pressure)
        {
            constexpr double rate = 48000.0, seconds = 10.0, lo = 40.0, hi = 6000.0;
            WhistleModel model;
            applyTestArgs (model);
            model.setGeometry (g);
            model.prepare (rate);
            model.setVoicing (voicing);
            model.vortexLoss = voicing.vortexLoss;
            auto controls = controlsFor (c.openness (g));
            std::vector<float> out ((size_t) (seconds * rate), 0.0f);
            pressure.assign (out.size(), 0.0);
            const int block = (int) (rate * 0.002);
            for (int start = 0; start < (int) out.size(); start += block)
            {
                const double p = lo * std::pow (hi / lo, start / (seconds * rate));
                controls.mouthPressure = (float) p;
                model.setControls (controls);
                const int count = std::min (block, (int) out.size() - start);
                model.render (out.data() + start, count);
                for (int k = 0; k < count; ++k) pressure[(size_t) (start + k)] = p;
            }
            return out;
        };

        // Swells in the recording: runs of >= 1 s with one pitch (within 150 c), within 45 dB of the loudest.
        struct Swell { double from = 0.0, to = 0.0, hz = 0.0; std::vector<Frame> frames; };
        double minSeconds = 1.0;  // min=<s>: the shortest run that counts as a note (shorter notes in a tune)
        for (int k = 4; k < argc; ++k)
            if (juce::String (argv[k]).startsWith ("min=")) minSeconds = juce::String (argv[k]).fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
        std::vector<Swell> swells;
        double recordingRate = 48000.0;
        std::vector<float> recorded;
        const juce::String source = juce::String::fromUTF8 (argv[2]);
        const bool modelOnly = source.startsWith ("model:");
        if (modelOnly)
        {
            // A check of the tool: the model's own swell analysed as if it were a recording.
            const juce::String name = source.fromFirstOccurrenceOf (":", false, false);
            const ChartFingering* c = nullptr;
            for (const auto& entry : chartFor (g.chart))
                if (noteName (lowest * std::pow (2.0, entry.semitones / 12.0)) == name.toStdString()) { c = &entry; break; }
            if (c == nullptr) { std::printf ("No chart note %s\n", name.toRawUTF8()); return 1; }
            std::vector<double> pressure;
            recorded = modelSwell (*c, pressure);
            const double hz = lowest * std::pow (2.0, c->semitones / 12.0);
            Swell s;
            s.hz = hz;
            s.frames = analyseFrames (recorded, recordingRate, hz, nullptr);
            s.to = (double) recorded.size() / recordingRate;
            swells.push_back (s);
        }
        else
        {
            juce::AudioFormatManager formats;
            formats.registerBasicFormats();
            const juce::File file = juce::File::getCurrentWorkingDirectory().getChildFile (source);
            std::unique_ptr<juce::AudioFormatReader> reader (formats.createReaderFor (file));
            if (reader == nullptr) { std::printf ("Can't read %s\n", argv[2]); return 1; }
            juce::AudioBuffer<float> audio ((int) reader->numChannels, (int) reader->lengthInSamples);
            reader->read (&audio, 0, (int) reader->lengthInSamples, 0, true, true);
            recorded.assign (audio.getReadPointer (0), audio.getReadPointer (0) + audio.getNumSamples());
            recordingRate = reader->sampleRate;

            // Coarse pitch every 20 ms: the strongest peak 200-2600 Hz, moved down an octave (or a fifth's worth)
            // when that has a peak nearly as strong.
            const auto coarse = [&]
            {
                std::vector<Frame> out;
                for (const auto& f : analyseFrames (recorded, recordingRate, 0.0, nullptr)) out.push_back (f);
                return out;
            }();
            int order = 10;
            while ((1 << order) < (int) (0.085 * recordingRate)) ++order;
            const size_t n = (size_t) 1 << order, hop = (size_t) (0.02 * recordingRate);
            juce::dsp::FFT fft (order);
            std::vector<float> buffer (2 * n);
            const double binHz = recordingRate / (double) n;
            std::vector<double> pitch (coarse.size(), 0.0);
            double loudest = -200.0;
            for (const auto& f : coarse) loudest = std::max (loudest, f.level);
            for (size_t i = 0; i < coarse.size(); ++i)
            {
                if (coarse[i].level < loudest - 45.0) continue;
                std::fill (buffer.begin(), buffer.end(), 0.0f);
                for (size_t k = 0; k < n; ++k)
                    buffer[k] = recorded[i * hop + k] * (float) (0.5 - 0.5 * std::cos (2.0 * juce::MathConstants<double>::pi * (double) k / (double) n));
                fft.performFrequencyOnlyForwardTransform (buffer.data());
                auto mag = [&] (double hz) { double m = 0.0; for (int b = (int) (hz * 0.97 / binHz); b <= (int) (hz * 1.03 / binHz) + 1; ++b) m = std::max (m, (double) buffer[(size_t) b]); return m; };
                int best = (int) (200.0 / binHz);
                for (int b = best; b < (int) (2600.0 / binHz); ++b)
                    if (buffer[(size_t) b] > buffer[(size_t) best]) best = b;
                double hz = best * binHz;
                for (int d : { 3, 2 })
                    if (hz / d > 200.0 && mag (hz / d) > 0.25 * buffer[(size_t) best]) { hz /= d; break; }
                pitch[i] = hz;
            }
            size_t i = 0;
            while (i < pitch.size())
            {
                if (pitch[i] <= 0.0) { ++i; continue; }
                size_t j = i + 1;
                while (j < pitch.size() && pitch[j] > 0.0 && std::abs (1200.0 * std::log2 (pitch[j] / pitch[i])) < 150.0) ++j;
                if ((double) (j - i) * 0.02 >= minSeconds)
                {
                    std::vector<double> run (pitch.begin() + (long) i, pitch.begin() + (long) j);
                    std::sort (run.begin(), run.end());
                    Swell s;
                    s.hz = run[run.size() / 2];
                    s.from = (double) i * 0.02;
                    s.to = (double) j * 0.02;
                    const size_t a = i * hop, b = std::min (recorded.size(), j * hop + n);
                    s.frames = analyseFrames (std::vector<float> (recorded.begin() + (long) a, recorded.begin() + (long) b), recordingRate, s.hz, nullptr);
                    for (auto& f : s.frames) f.t += s.from;
                    swells.push_back (s);
                }
                i = j;
            }
        }

        // pressure=<WhistleSim recording .csv>: the mouth pressure WARBL measured while the recording was made (WARBL's
        // mouthpiece in the mouth beside the whistle's, its vent taped). It is lined up with the sound by its envelope.
        std::vector<double> pressureMs, pressurePa;  // WARBL's clock (ms) and mouth pressure (Pa)
        // mapped=1: the model gets the measured breath through the app's breath response (the recording's sensor
        // settings, then the instrument's breath scale and curve), as when playing it; otherwise the mouth pressure
        // itself (the "real pressure" presets, made for that).
        response::Breath sensorBreath;
        // breathx=<factor>: the breath the model gets, times this (a player blows a model harder or softer than the
        // real whistle, by ear; one factor for the whole recording).
        bool mapBreath = false;
        double breathFactor = 1.0;
        for (int k = 4; k < argc; ++k)
        {
            if (juce::String (argv[k]) == "mapped=1") mapBreath = true;
            if (juce::String (argv[k]).startsWith ("breathx=")) breathFactor = juce::String (argv[k]).fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
        }
        auto modelPressure = [&] (double measured)
        {
            if (! std::isfinite (measured)) return 0.0;
            const double p = std::max (0.0, measured) * breathFactor;
            if (! mapBreath) return p;
            return (double) response::instrumentBreath (sensorBreath.map ((float) p), sensorBreath.outputMax, voicing.breathScale, voicing.breathCurve);
        };
        double mapA = 0.0, mapB = 1.0;              // WARBL ms = mapA + mapB * (recording s * 1000)
        for (int k = 4; k < argc; ++k)
            if (juce::String (argv[k]).startsWith ("pressure="))
            {
                const juce::File csvFile = juce::File::getCurrentWorkingDirectory().getChildFile (juce::String (argv[k]).fromFirstOccurrenceOf ("=", false, false));
                juce::StringArray lines;
                csvFile.readLines (lines);
                double pascalPerCount = 0.415148;
                std::vector<int> counts;
                for (const auto& line : lines)
                    if (line.startsWith ("# sensors "))
                    {
                        const auto o = juce::JSON::parse (line.fromFirstOccurrenceOf ("# sensors ", false, false));
                        auto get = [&] (const char* key, float& to) { if (o.hasProperty (key)) to = (float) (double) o[key]; };
                        get ("breathInputMin_Pa", sensorBreath.inputMin); get ("breathInputMax_Pa", sensorBreath.inputMax);
                        get ("breathCurve", sensorBreath.curve); get ("breathOutputMax_Pa", sensorBreath.outputMax);
                    }
                int timeColumn = -1, pressureColumn = -1;
                for (const auto& line : lines)
                {
                    if (line.startsWith ("#"))
                    {
                        if (line.contains ("pascal_per_count")) pascalPerCount = line.fromFirstOccurrenceOf ("pascal_per_count", false, false).trim().getDoubleValue();
                        continue;
                    }
                    const auto cells = juce::StringArray::fromTokens (line, ",", "");
                    if (timeColumn < 0) { timeColumn = cells.indexOf ("device_ms"); pressureColumn = cells.indexOf ("pressure14"); continue; }
                    if (cells.size() <= pressureColumn) continue;
                    pressureMs.push_back (cells[timeColumn].getDoubleValue());
                    counts.push_back (cells[pressureColumn].getIntValue());
                }
                if (counts.empty()) { std::printf ("No pressure frames in %s\n", csvFile.getFullPathName().toRawUTF8()); return 1; }
                // Zero: the reading WARBL rests at most often (not blown), which can drift a few counts from its calibration.
                std::map<int, int> histogram;
                for (int c : counts) ++histogram[c];
                const int rest = std::max_element (histogram.begin(), histogram.end(), [] (auto& a, auto& b) { return a.second < b.second; })->first;
                for (int c : counts) pressurePa.push_back ((c - rest) * pascalPerCount);

                // Envelope of the sound and the pressure on a 10 ms grid; the lag that best matches them, found
                // separately at the start and at the end (WARBL's clock and the recorder's drift apart a little).
                const size_t hop = (size_t) (0.01 * recordingRate);
                std::vector<double> envelope;
                for (size_t i = 0; i + hop <= recorded.size(); i += hop)
                {
                    double sum = 0.0;
                    for (size_t k2 = i; k2 < i + hop; ++k2) sum += (double) recorded[k2] * recorded[k2];
                    envelope.push_back (std::sqrt (sum / (double) hop));
                }
                const double p0 = pressureMs.front();
                std::vector<double> grid ((size_t) ((pressureMs.back() - p0) / 10.0) + 1, 0.0);
                std::vector<int> gridCount (grid.size(), 0);
                for (size_t i = 0; i < pressureMs.size(); ++i)
                {
                    const auto cell = (size_t) ((pressureMs[i] - p0) / 10.0);
                    grid[cell] += std::max (0.0, pressurePa[i]);
                    ++gridCount[cell];
                }
                for (size_t i = 0; i < grid.size(); ++i) grid[i] = gridCount[i] > 0 ? grid[i] / gridCount[i] : 0.0;
                auto bestLag = [&] (size_t from, size_t to)  // Audio cells [from, to): pressure cell = audio cell + lag
                {
                    long best = 0;
                    double bestScore = -1.0e30;
                    for (long lag = -(long) envelope.size(); lag < (long) grid.size(); ++lag)
                    {
                        double sxy = 0.0, sxx = 0.0, syy = 0.0;
                        size_t overlap = 0;
                        for (size_t i = from; i < to; ++i)
                        {
                            const long j = (long) i + lag;
                            if (j < 0 || j >= (long) grid.size()) continue;
                            ++overlap;
                            sxy += envelope[i] * grid[(size_t) j];
                            sxx += envelope[i] * envelope[i];
                            syy += grid[(size_t) j] * grid[(size_t) j];
                        }
                        if (overlap < (to - from) * 9 / 10) continue;  // The whole window must lie within the pressure log
                        const double score = sxx > 0.0 && syy > 0.0 ? sxy / std::sqrt (sxx * syy) : -1.0;
                        if (score > bestScore) { bestScore = score; best = lag; }
                    }
                    return std::make_pair (best, bestScore);
                };
                const size_t window = std::min (envelope.size(), (size_t) 2000);  // 20 s
                const auto [lagStart, scoreStart] = bestLag (0, window);
                const auto [lagEnd, scoreEnd] = bestLag (envelope.size() - window, envelope.size());
                // WARBL ms at audio cell i: p0 + 10 (i + lag), the lag moving linearly from the start's to the end's.
                const double iStart = window / 2.0, iEnd = (double) envelope.size() - window / 2.0;
                mapB = 1.0 + (double) (lagEnd - lagStart) / std::max (1.0, iEnd - iStart);
                mapA = p0 + 10.0 * ((double) lagStart - (mapB - 1.0) * iStart);
                std::printf ("Pressure from %s: %d frames, zero at %d counts, lined up with the sound (match %.2f at the start, %.2f at the end;"
                             " clocks differ by %+.0f ppm)\n", csvFile.getFileName().toRawUTF8(), (int) counts.size(), rest, scoreStart, scoreEnd,
                             (mapB - 1.0) * 1.0e6);
            }
        // Mouth pressure at a time in the recording (s): the mean over the 20 ms around it, or over breath=<ms>
        // (breath=0: the nearest frame, as the app gets them, for attacks).
        double breathWindowMs = 20.0;
        for (int k = 4; k < argc; ++k)
            if (juce::String (argv[k]).startsWith ("breath="))
                breathWindowMs = juce::String (argv[k]).fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
        auto pressureAtSeconds = [&] (double seconds)
        {
            if (pressureMs.empty()) return 0.0;
            const double ms = mapA + mapB * seconds * 1000.0;
            auto lo = std::lower_bound (pressureMs.begin(), pressureMs.end(), ms - 0.5 * breathWindowMs), hi = std::upper_bound (pressureMs.begin(), pressureMs.end(), ms + 0.5 * breathWindowMs);
            if (lo >= hi && breathWindowMs < 10.0 && ms >= pressureMs.front() && ms <= pressureMs.back())
            {
                auto next = std::lower_bound (pressureMs.begin(), pressureMs.end(), ms);
                if (next == pressureMs.end() || (next != pressureMs.begin() && ms - *(next - 1) < *next - ms)) --next;
                return pressurePa[(size_t) (next - pressureMs.begin())];
            }
            if (lo >= hi) return std::nan ("");
            double sum = 0.0;
            for (auto it = lo; it != hi; ++it) sum += pressurePa[(size_t) (it - pressureMs.begin())];
            return sum / (double) (hi - lo);
        };
        for (auto& s : swells)
            for (auto& f : s.frames) f.pressure = pressureAtSeconds (f.t);

        // follow=<note>@<from>-<to>,...: the model fingered as that chart note and blown with the measured mouth
        // pressure over that stretch of the recording (s), and the register changes of both, with the pressure at
        // each: the real breaks and returns against the model's on the same breath.
        for (int k = 4; k < argc; ++k)
            if (juce::String (argv[k]).startsWith ("follow="))
            {
                if (pressureMs.empty()) { std::printf ("follow= needs pressure=\n"); return 1; }
                const auto spans = juce::StringArray::fromTokens (juce::String (argv[k]).fromFirstOccurrenceOf ("=", false, false), ",", "");
                // wav=<prefix>: every span's model sound at its place in the recording (<prefix>-follow.wav).
                std::vector<float> timeline ((size_t) ((double) recorded.size() / recordingRate * 48000.0), 0.0f);
                for (const auto& span : spans)
                {
                    const auto noteText = span.upToFirstOccurrenceOf ("@", false, false);
                    const double from = span.fromFirstOccurrenceOf ("@", false, false).upToFirstOccurrenceOf ("-", false, false).getDoubleValue();
                    const double to = span.fromLastOccurrenceOf ("-", false, false).getDoubleValue();
                    const ChartFingering* chartNote = nullptr;
                    for (const auto& c : chartFor (g.chart))
                    {
                        const auto open = c.openness (g);
                        const auto res = resonances (g, open, lowest * 0.6, 8000.0);
                        if (c.reg == 1 && ! res.empty() && juce::String (noteName (res[0])) == noteText) { chartNote = &c; break; }
                    }
                    if (chartNote == nullptr) { std::printf ("follow: no low-register chart note %s\n", noteText.toRawUTF8()); continue; }
                    const auto open = chartNote->openness (g);
                    const auto res = resonances (g, open, lowest * 0.6, 8000.0);
                    constexpr double rate = 48000.0;
                    auto pressureAt = [&] (double t) { return modelPressure (pressureAtSeconds (from + t)); };
                    const auto modelOut = playGesture (g, voicing, open, pressureAt, to - from, rate);
                    for (size_t i = 0, at = (size_t) (from * rate); i < modelOut.size() && at + i < timeline.size(); ++i)
                        timeline[at + i] = modelOut[i];
                    // Register (1 = the note's own resonance) every 50 ms, a change counted once it holds 100 ms.
                    auto registers = [&] (const std::vector<float>& x, double xRate, double offset)
                    {
                        std::vector<std::pair<double, int>> out;  // (time in the recording, register)
                        const auto length = (size_t) (0.1 * xRate + xRate / 120.0) + 4;
                        for (double t = 0.12; t < to - from; t += 0.05)
                        {
                            const auto end = (size_t) ((offset + t) * xRate);
                            if (end > x.size() || end < length) break;
                            int reg = 0;
                            if (levelDb (x, end - (size_t) (0.04 * xRate), end) > -50.0)
                            {
                                const std::vector<float> chunk (x.begin() + (long) (end - length), x.begin() + (long) end);
                                double clarity = 0.0;
                                const double f = measurePitch (chunk, xRate, clarity);
                                for (size_t r = 0; f > 0.0 && clarity > 0.8 && r < res.size(); ++r)
                                    if (std::abs (1200.0 * std::log2 (f / res[r])) < 110.0) reg = (int) r + 1;
                            }
                            out.push_back ({ from + t, reg });
                        }
                        return out;
                    };
                    auto changes = [&] (const std::vector<std::pair<double, int>>& regs)
                    {
                        juce::String text;
                        int held = 0, run = 0, candidate = 0;
                        double candidateAt = 0.0;
                        for (const auto& [t, reg] : regs)
                        {
                            if (reg == 0) continue;
                            if (reg == candidate) ++run; else { candidate = reg; run = 1; candidateAt = t; }
                            if (run == 2 && candidate != held)
                            {
                                if (held != 0)
                                    text << "  " << held << ">" << candidate << " @" << juce::String (pressureAtSeconds (candidateAt - 0.05), 0);
                                else
                                    text << "  " << candidate << " from " << juce::String (pressureAtSeconds (candidateAt - 0.05), 0);
                                held = candidate;
                            }
                        }
                        return text;
                    };
                    std::printf ("%s %.1f-%.1f s, fingering %s (Pa where each register change happens)\n  recording:%s\n  model:    %s\n",
                                 noteText.toRawUTF8(), from, to, chartNote->holePattern (g).c_str(), changes (registers (recorded, recordingRate, from)).toRawUTF8(),
                                 changes (registers (modelOut, rate, 0.0)).toRawUTF8());
                }
                saveWavArg (argc, argv, "follow", timeline, 48000.0);
                return 0;
            }

        // tune: the whole recording played on the model with the measured breath and the fingering read from the
        // recorded pitch (WARBL's holes are not fingered when it only measures the breath): how often the model
        // plays the note the player did, and where it doesn't. wav=<prefix> saves the model's version.
        for (int k = 4; k < argc; ++k)
            if (juce::String (argv[k]) == "tune")
            {
                if (pressureMs.empty()) { std::printf ("tune needs pressure=\n"); return 1; }
                // Every chart note (its nominal pitch), with its fingering. A sound is taken as the nearest of them
                // within 70 c (real whistles play some notes ~50 c off the tempered scale).
                std::vector<std::pair<double, Openness>> notes;
                for (const auto& c : chartFor (g.chart))
                {
                    const double hz = lowest * std::pow (2.0, c.semitones / 12.0);
                    if (std::none_of (notes.begin(), notes.end(), [&] (auto& n) { return std::abs (1200.0 * std::log2 (n.first / hz)) < 50.0; }))
                        notes.push_back ({ hz, c.openness (g) });
                }
                auto noteAt = [&] (const std::vector<float>& x, double xRate, double t) -> int
                {
                    const auto length = (size_t) (0.1 * xRate + xRate / 120.0) + 4;
                    const auto end = (size_t) (t * xRate);
                    if (end > x.size() || end < length || levelDb (x, end - (size_t) (0.03 * xRate), end) < -50.0) return -1;
                    const std::vector<float> chunk (x.begin() + (long) (end - length), x.begin() + (long) end);
                    double clarity = 0.0;
                    const double f = measurePitch (chunk, xRate, clarity);
                    if (f <= 0.0 || clarity < 0.8) return -1;
                    int best = -1;
                    double bestCents = 70.0;
                    for (size_t n = 0; n < notes.size(); ++n)
                    {
                        const double cents = std::abs (1200.0 * std::log2 (f / notes[n].first));
                        if (cents < bestCents) { bestCents = cents; best = (int) n; }
                    }
                    return best;
                };
                auto pitchAt = [&] (const std::vector<float>& x, double xRate, double t) -> double
                {
                    const auto length = (size_t) (0.1 * xRate + xRate / 120.0) + 4;
                    const auto end = (size_t) (t * xRate);
                    if (end > x.size() || end < length || levelDb (x, end - (size_t) (0.03 * xRate), end) < -50.0) return 0.0;
                    const std::vector<float> chunk (x.begin() + (long) (end - length), x.begin() + (long) end);
                    double clarity = 0.0;
                    const double f = measurePitch (chunk, xRate, clarity);
                    return clarity > 0.8 ? f : 0.0;
                };
                auto nameOf = [&] (int n) { return n < 0 ? std::string ("nothing") : noteName (notes[(size_t) n].first); };
                // The fingering over time: each recognised note's, from 60 ms before it is heard (the pitch is
                // measured over the 0.1 s before), held through gaps.
                constexpr double hop = 0.02, lead = 0.06;
                const double seconds = (double) recorded.size() / recordingRate;
                std::vector<int> heard, fingering;
                int current = 0;
                for (double t = 0.12; t < seconds; t += hop)
                {
                    heard.push_back (noteAt (recorded, recordingRate, t));
                    if (heard.back() >= 0) current = heard.back();
                    fingering.push_back (current);
                }
                constexpr double rate = 48000.0;
                WhistleModel model;
                applyTestArgs (model);
                model.setGeometry (g);
                model.prepare (rate);
                model.setVoicing (voicing);
                model.vortexLoss = voicing.vortexLoss;
                std::vector<float> out ((size_t) (seconds * rate), 0.0f);
                const int block = (int) (rate * 0.002);
                for (int start = 0; start < (int) out.size(); start += block)
                {
                    const double t = start / rate;
                    const auto frame = (size_t) std::clamp ((t + lead - 0.12) / hop, 0.0, (double) fingering.size() - 1.0);
                    auto controls = controlsFor (notes[(size_t) fingering[frame]].second);
                    controls.mouthPressure = (float) modelPressure (pressureAtSeconds (t));
                    model.setControls (controls);
                    model.render (out.data() + start, std::min (block, (int) out.size() - start));
                }
                saveWavArg (argc, argv, "tune", out, rate);
                // Agreement while the player blows (60 Pa or more), and the stretches (100 ms or more) where the
                // model plays another note than the player.
                int both = 0, same = 0, sameRegister = 0, wrongModel = -1, wrongHeard = -1;
                std::vector<double> centsOff;  // Model against player, where both play the same note within 150 c
                double wrongFrom = -1.0;
                juce::String report;
                for (size_t i = 0; i < heard.size(); ++i)
                {
                    const double t = 0.12 + (double) i * hop;
                    const int m = noteAt (out, rate, t);
                    const double p = pressureAtSeconds (t - 0.05);
                    const bool counted = heard[i] >= 0 && std::isfinite (p) && p >= 60.0;
                    const bool wrong = counted && m != heard[i];
                    if (counted) { ++both; if (! wrong) ++same; }
                    if (counted)
                    {
                        const double fr = pitchAt (recorded, recordingRate, t), fm = pitchAt (out, rate, t);
                        if (fr > 0.0 && fm > 0.0)
                        {
                            const double cents = 1200.0 * std::log2 (fm / fr);
                            if (std::abs (cents) < 150.0) { ++sameRegister; centsOff.push_back (cents); }
                        }
                    }
                    if (wrong && wrongFrom < 0.0) { wrongFrom = t; wrongModel = m; wrongHeard = heard[i]; }
                    if (! wrong && wrongFrom >= 0.0)
                    {
                        if (t - wrongFrom >= 0.1)
                            report << juce::String::formatted ("  %6.2f s %4.0f ms  played %-4s model %-7s at %4.0f Pa\n", wrongFrom, 1000.0 * (t - wrongFrom),
                                                               nameOf (wrongHeard).c_str(), nameOf (wrongModel).c_str(), pressureAtSeconds (wrongFrom - 0.05));
                        wrongFrom = -1.0;
                    }
                }
                std::sort (centsOff.begin(), centsOff.end());
                const double medianCents = centsOff.empty() ? 0.0 : centsOff[centsOff.size() / 2];
                std::printf ("Tune: the model plays the player's note %.0f %% of the time (%d of %d frames with a clear note), the\n"
                             "same note within 150 c %.0f %%, there %+.0f c from the player's pitch (median).\n"
                             "Where it plays another note, for 100 ms or more:\n%s",
                             100.0 * same / std::max (1, both), same, both, 100.0 * sameRegister / std::max (1, both), medianCents, report.toRawUTF8());
                return 0;
            }

        // track: the whole recording every 50 ms, mouth pressure against pitch and level, to find where the real
        // instrument breaks (a pitch jump of about an octave or more while the pressure rises).
        for (int k = 4; k < argc; ++k)
            if (juce::String (argv[k]) == "track")
            {
                std::printf ("    time     Pa    pitch (Hz, clarity)   level dB\n");
                const auto hop = (size_t) (0.05 * recordingRate);
                for (size_t end = (size_t) (0.12 * recordingRate); end < recorded.size(); end += hop)
                {
                    const std::vector<float> chunk (recorded.begin() + (long) (end - (size_t) (0.12 * recordingRate)), recorded.begin() + (long) end);
                    double clarity = 0.0;
                    const double f = measurePitch (chunk, recordingRate, clarity);
                    const double level = levelDb (recorded, end - hop, end);
                    if (level < -50.0) continue;
                    std::printf ("  %7.2f  %5.0f   %7.1f %-6s (%.2f)   %6.1f\n", (double) end / recordingRate, pressureAtSeconds ((double) end / recordingRate - 0.025),
                                 clarity > 0.8 ? f : 0.0, clarity > 0.8 ? noteName (f).c_str() : "-", clarity, level);
                }
                return 0;
            }

        std::printf ("%s: %d swell(s); against %s.\n"
                     "Rows: level below the swell's loudest point. Pitch in cents re the swell's median; bright = mean of H7-H10 (dB re H1).\n",
                     source.toRawUTF8(), (int) swells.size(), g.name.c_str());
        for (const auto& s : swells)
        {
            const auto* c = fingeringFor (s.hz);
            std::printf ("\n%s %.0f Hz (%.1f-%.1f s)%s%s\n", noteName (s.hz).c_str(), s.hz, s.from, s.to, c ? ", fingering " : "  (no chart note)",
                         c ? c->holePattern (g).c_str() : "");
            if (c == nullptr) continue;
            const double nominal = lowest * std::pow (2.0, c->semitones / 12.0);
            std::vector<double> pressure;
            const auto played = modelSwell (*c, pressure);
            const auto model = analyseFrames (played, 48000.0, nominal, &pressure);

            // Per 3 dB level band below each swell's loudest sounding frame: medians.
            // Only the unbroken run of tone around the loudest frame (gaps up to 60 ms): a faint tone at a much
            // softer breath, cut off from the note by silence, is another regime.
            auto bands = [] (const std::vector<Frame>& frames)
            {
                double top = -200.0;
                size_t loudestAt = 0;
                for (size_t k = 0; k < frames.size(); ++k)
                    if (frames[k].hz > 0.0 && frames[k].level > top) { top = frames[k].level; loudestAt = k; }
                auto runEnd = [&] (int direction)
                {
                    long k = (long) loudestAt, last = k;
                    for (int gap = 0; k >= 0 && k < (long) frames.size() && gap <= 3; k += direction)
                        if (frames[(size_t) k].hz > 0.0) { last = k; gap = 0; } else ++gap;
                    return (size_t) last;
                };
                const size_t first = runEnd (-1), last = runEnd (1);
                std::vector<std::vector<const Frame*>> out (12);
                for (size_t k = first; k <= last && ! frames.empty(); ++k)
                    if (const auto& f = frames[k]; f.hz > 0.0)
                    {
                        const int band = (int) ((top - f.level) / 3.0);
                        if (band >= 0 && band < 12) out[(size_t) band].push_back (&f);
                    }
                return out;
            };
            // The same run, by pitch: 10-cent bands below its highest pitch (98th percentile), where both a player's
            // swell and the model's stop, just short of the break. The pitch rises with the breath, so this lines the
            // two up by breath without knowing the recording's pressure.
            auto pitchBands = [&bands] (const std::vector<Frame>& frames)
            {
                std::vector<const Frame*> run;
                for (const auto& band : bands (frames))
                    for (const auto* f : band) run.push_back (f);
                std::vector<double> hz;
                for (const auto* f : run) hz.push_back (f->hz);
                std::sort (hz.begin(), hz.end());
                std::vector<std::vector<const Frame*>> out (12);
                if (hz.empty()) return std::make_pair (out, 0.0);
                const double top = hz[(size_t) (0.98 * (double) (hz.size() - 1))];
                double loudest = -200.0;
                for (const auto* f : run) loudest = std::max (loudest, f->level);
                for (const auto* f : run)
                {
                    const int band = (int) std::floor (1200.0 * std::log2 (top / f->hz) / 10.0);
                    if (band >= 0 && band < 12) out[(size_t) band].push_back (f);
                }
                return std::make_pair (out, loudest);
            };
            auto median = [] (std::vector<double> v) { if (v.empty()) return std::nan (""); std::sort (v.begin(), v.end()); return v[v.size() / 2]; };
            auto medianPitch = [&] (const std::vector<Frame>& frames) { std::vector<double> v; for (const auto& f : frames) if (f.hz > 0.0) v.push_back (f.hz); return median (v); };
            const auto rec = bands (s.frames), mod = bands (model);
            const double recMid = medianPitch (s.frames), modMid = medianPitch (model);
            {
                // Absolute pitch: both medians, and the tube's resonance for the fingering (the model's; the register's).
                const auto r = resonances (g, c->openness (g), 100.0, 6000.0);
                const double tube = r.size() >= (size_t) c->reg ? r[(size_t) c->reg - 1] : 0.0;
                std::printf ("  median pitch: recording %.1f Hz, model %.1f Hz (%+.0f c); model tube resonance %.1f Hz (recording %+.0f c, model %+.0f c from it)\n",
                             recMid, modMid, 1200.0 * std::log2 (modMid / recMid), tube, 1200.0 * std::log2 (recMid / tube), 1200.0 * std::log2 (modMid / tube));
            }
            std::printf ("   level  | recording: frames  pitch   H2  H3  H5 bright | model: frames  pitch   H2  H3  H5 bright     Pa\n");
            for (size_t b = 0; b < 12; ++b)
            {
                if (rec[b].empty() && mod[b].empty()) continue;
                std::printf ("  %3d dB  |", -3 * (int) b);
                for (int side = 0; side < 2; ++side)
                {
                    const auto& fs = side == 0 ? rec[b] : mod[b];
                    const double mid = side == 0 ? recMid : modMid;
                    if (fs.empty()) { std::printf ("%s%34s", side == 0 ? "" : " |", ""); continue; }
                    std::vector<double> cents, h2, h3, h5, bright, pa;
                    for (const auto* f : fs)
                    {
                        cents.push_back (1200.0 * std::log2 (f->hz / mid));
                        h2.push_back (f->h[2]); h3.push_back (f->h[3]); h5.push_back (f->h[5]);
                        bright.push_back ((f->h[7] + f->h[8] + f->h[9] + f->h[10]) / 4.0);
                        pa.push_back (f->pressure);
                    }
                    std::printf ("%s %9d %+6.0f %4.0f %3.0f %3.0f %6.0f", side == 0 ? "" : " |       ", (int) fs.size(), median (cents), median (h2), median (h3), median (h5), median (bright));
                    if (side == 1) std::printf ("  %5.0f", median (pa));
                }
                std::printf ("\n");
            }
            // In one line each: over the run of tone, the pitch span (5th percentile to the top, cents), the level span
            // (5th percentile to the loudest, dB), and the brightness (H7-H10 re H1) in the softest fifth of the run's
            // pitch range and within 10 c of its top.
            auto summary = [&] (const char* who, const std::vector<Frame>& frames)
            {
                std::vector<const Frame*> run;
                for (const auto& band : bands (frames)) for (const auto* f : band) run.push_back (f);
                if (run.size() < 5) { std::printf ("  %-9s (no run of tone)\n", who); return; }
                std::vector<double> hz, level;
                for (const auto* f : run) { hz.push_back (f->hz); level.push_back (f->level); }
                std::sort (hz.begin(), hz.end());
                std::sort (level.begin(), level.end());
                const double top = hz[(size_t) (0.98 * (double) (hz.size() - 1))], low = hz[(size_t) (0.05 * (double) (hz.size() - 1))];
                const double span = 1200.0 * std::log2 (top / low);
                std::vector<double> soft, high;
                for (const auto* f : run)
                {
                    const double below = 1200.0 * std::log2 (top / f->hz), bright = (f->h[7] + f->h[8] + f->h[9] + f->h[10]) / 4.0;
                    if (below <= 10.0) high.push_back (bright);
                    if (below >= 0.8 * span) soft.push_back (bright);
                }
                std::printf ("  %-9s pitch span %4.0f c, level span %5.1f dB, bright soft %5.0f top %5.0f dB\n", who, span,
                             level.back() - level[(size_t) (0.05 * (double) (level.size() - 1))], median (soft), median (high));
            };
            summary ("recording", s.frames);
            summary ("model", model);
            if (! pressureMs.empty())
            {
                // By the measured mouth pressure: the recording's tone in bands 19 % apart (a quarter of a doubling),
                // and the model held steady at each band's pressure (0.5 s, the last 0.25 s measured). Pitch in cents from
                // the chart note; level re the loudest band; bright = mean of H7-H10.
                std::vector<const Frame*> run;
                for (const auto& band : bands (s.frames)) for (const auto* f : band) if (std::isfinite (f->pressure)) run.push_back (f);
                if (run.size() < 5) continue;
                std::vector<double> ps;
                for (const auto* f : run) ps.push_back (f->pressure);
                std::sort (ps.begin(), ps.end());
                std::printf ("  measured mouth pressure while the tone sounds: %.0f Pa (5th percentile) to %.0f Pa (95th), median %.0f\n",
                             ps[(size_t) (0.05 * (double) (ps.size() - 1))], ps[(size_t) (0.95 * (double) (ps.size() - 1))], ps[ps.size() / 2]);
                std::map<int, std::vector<const Frame*>> byPressure;
                for (const auto* f : run)
                    if (f->pressure > 10.0) byPressure[(int) std::floor (4.0 * std::log2 (f->pressure / 10.0))].push_back (f);
                struct Row { double pa, level, cents, h2, h3, h5, bright; bool ok; };
                std::vector<std::pair<Row, Row>> rows;
                double recTop = -200.0, modTop = -200.0;
                for (const auto& [band, fs] : byPressure)
                {
                    if (fs.size() < 3) continue;
                    std::vector<double> pa, level, cents, h2, h3, h5, bright;
                    for (const auto* f : fs)
                    {
                        pa.push_back (f->pressure); level.push_back (f->level); cents.push_back (1200.0 * std::log2 (f->hz / nominal));
                        h2.push_back (f->h[2]); h3.push_back (f->h[3]); h5.push_back (f->h[5]);
                        bright.push_back ((f->h[7] + f->h[8] + f->h[9] + f->h[10]) / 4.0);
                    }
                    Row r { median (pa), median (level), median (cents), median (h2), median (h3), median (h5), median (bright), true };
                    recTop = std::max (recTop, r.level);
                    // The model held at that pressure
                    constexpr double rate = 48000.0;
                    WhistleModel m;
                    applyTestArgs (m);
                    m.setGeometry (g);
                    m.prepare (rate);
                    m.setVoicing (voicing);
                    m.vortexLoss = voicing.vortexLoss;
                    auto controls = controlsFor (c->openness (g));
                    std::vector<float> out ((size_t) (0.5 * rate), 0.0f);
                    const int block = (int) (rate * 0.002);
                    for (int start = 0; start < (int) out.size(); start += block)
                    {
                        controls.mouthPressure = (float) (r.pa * std::min (1.0, start / (rate * 0.04)));
                        m.setControls (controls);
                        m.render (out.data() + start, std::min (block, (int) out.size() - start));
                    }
                    const auto mf = analyseFrames (std::vector<float> (out.end() - (long) (0.25 * rate), out.end()), rate, nominal, nullptr);
                    std::vector<double> ml, mc, m2, m3, m5, mb;
                    for (const auto& f : mf)
                        if (f.hz > 0.0)
                        {
                            ml.push_back (f.level); mc.push_back (1200.0 * std::log2 (f.hz / nominal));
                            m2.push_back (f.h[2]); m3.push_back (f.h[3]); m5.push_back (f.h[5]); mb.push_back ((f.h[7] + f.h[8] + f.h[9] + f.h[10]) / 4.0);
                        }
                    Row mr { r.pa, median (ml), median (mc), median (m2), median (m3), median (m5), median (mb), ! ml.empty() };
                    if (mr.ok) modTop = std::max (modTop, mr.level);
                    rows.emplace_back (r, mr);
                }
                std::printf ("     Pa  | recording: level cents   H2  H3  H5 bright | model: level cents   H2  H3  H5 bright\n");
                for (const auto& [r, mr] : rows)
                {
                    std::printf ("  %5.0f  |          %+6.1f %+5.0f %4.0f %3.0f %3.0f %6.0f |", r.pa, r.level - recTop, r.cents, r.h2, r.h3, r.h5, r.bright);
                    if (mr.ok) std::printf ("        %+6.1f %+5.0f %4.0f %3.0f %3.0f %6.0f\n", mr.level - modTop, mr.cents, mr.h2, mr.h3, mr.h5, mr.bright);
                    else std::printf ("        (not this note)\n");
                }
                // The player stopped just before the break: the model shouldn't still hold the note well beyond that.
                {
                    const double beyond = 1.6 * ps[(size_t) (0.95 * (double) (ps.size() - 1))];
                    constexpr double rate = 48000.0;
                    WhistleModel m;
                    applyTestArgs (m);
                    m.setGeometry (g);
                    m.prepare (rate);
                    m.setVoicing (voicing);
                    m.vortexLoss = voicing.vortexLoss;
                    auto controls = controlsFor (c->openness (g));
                    std::vector<float> out ((size_t) (0.5 * rate), 0.0f);
                    const int block = (int) (rate * 0.002);
                    for (int start = 0; start < (int) out.size(); start += block)
                    {
                        controls.mouthPressure = (float) (beyond * std::min (1.0, start / (rate * 0.04)));
                        m.setControls (controls);
                        m.render (out.data() + start, std::min (block, (int) out.size() - start));
                    }
                    int sounding = 0, total = 0;
                    for (const auto& f : analyseFrames (std::vector<float> (out.end() - (long) (0.25 * rate), out.end()), rate, nominal, nullptr))
                    {
                        ++total;
                        sounding += f.hz > 0.0 ? 1 : 0;
                    }
                    std::printf ("  beyond: at %.0f Pa (1.6 x the top) the model %s\n", beyond, sounding * 2 > total ? "still plays this note" : "has left it");
                }
            }
            const auto [recP, recTop] = pitchBands (s.frames);
            const auto [modP, modTop] = pitchBands (model);
            std::printf ("   pitch  | recording: frames  level   H2  H3  H5 bright | model: frames  level   H2  H3  H5 bright     Pa\n");
            for (size_t b = 0; b < 12; ++b)
            {
                if (recP[b].empty() && modP[b].empty()) continue;
                std::printf ("  %4d c  |", -10 * (int) b);
                for (int side = 0; side < 2; ++side)
                {
                    const auto& fs = side == 0 ? recP[b] : modP[b];
                    const double top = side == 0 ? recTop : modTop;
                    if (fs.empty()) { std::printf ("%s%34s", side == 0 ? "" : " |", ""); continue; }
                    std::vector<double> level, h2, h3, h5, bright, pa;
                    for (const auto* f : fs)
                    {
                        level.push_back (f->level - top);
                        h2.push_back (f->h[2]); h3.push_back (f->h[3]); h5.push_back (f->h[5]);
                        bright.push_back ((f->h[7] + f->h[8] + f->h[9] + f->h[10]) / 4.0);
                        pa.push_back (f->pressure);
                    }
                    std::printf ("%s %9d %+6.1f %4.0f %3.0f %3.0f %6.0f", side == 0 ? "" : " |       ", (int) fs.size(), median (level), median (h2), median (h3), median (h5), median (bright));
                    if (side == 1) std::printf ("  %5.0f", median (pa));
                }
                std::printf ("\n");
            }
        }
        return 0;
    }

    if (mode == "analyse")  // analyse <file.wav> [<preset>|all] [options]: a recorded scale note by note; with a preset, the model's too
    {
        if (argc < 3)
        {
            std::printf ("analyse <file.wav> [<preset>]\n");
            return 1;
        }
        struct NoteAnalysis
        {
            double start = 0.0, length = 0.0, hz = 0.0, cents = 0.0, wobble = 0.0, levelDb = 0.0, centroid = 0.0, attackMs = 0.0;
            std::array<double, 13> harmonics {};  // dB re the fundamental, 1..12
            std::array<double, 4> noise {};       // dB re the fundamental: median between harmonics in 1-2, 2-4, 4-8, 8-12 kHz
        };

        // Note by note: frames every 10 ms (40 ms windows) with level and pitch; runs of steady pitch are notes.
        bool keepAll = false;
        for (int k = 3; k < argc; ++k)
            keepAll = keepAll || juce::String (argv[k]) == "all";
        auto analyse = [keepAll] (const std::vector<float>& x, double rate)
        {
            const auto hop = (size_t) (0.01 * rate), window = (size_t) (0.04 * rate);
            struct FrameInfo { double level, hz; };
            std::vector<FrameInfo> frames;
            const int minLag = (int) (rate / 2500.0), maxLag = (int) (rate / 140.0);
            for (size_t start = 0; start + window + (size_t) maxLag + 1 < x.size(); start += hop)
            {
                double energy = 0.0;
                for (size_t i = 0; i < window; ++i)
                    energy += (double) x[start + i] * x[start + i];
                const double level = 10.0 * std::log10 (energy / (double) window + 1e-20);
                // Normalised autocorrelation, first peak near the best one.
                std::vector<double> r ((size_t) maxLag + 2, 0.0);
                double best = 0.0;
                for (int lag = minLag; lag <= maxLag + 1; ++lag)
                {
                    double sum = 0.0, e2 = 0.0;
                    for (size_t i = 0; i < window; i += 2)
                    {
                        sum += (double) x[start + i] * x[start + i + (size_t) lag];
                        e2 += (double) x[start + i + (size_t) lag] * x[start + i + (size_t) lag];
                    }
                    r[(size_t) lag] = sum / std::sqrt (energy * 0.5 * e2 + 1e-30);
                    if (lag <= maxLag)
                        best = std::max (best, r[(size_t) lag]);
                }
                double hz = 0.0;
                if (best > 0.85)
                    for (int lag = minLag + 1; lag <= maxLag; ++lag)
                        if (r[(size_t) lag] >= 0.92 * best && r[(size_t) lag] >= r[(size_t) lag - 1] && r[(size_t) lag] >= r[(size_t) lag + 1])
                        {
                            const double den = r[(size_t) lag - 1] - 2.0 * r[(size_t) lag] + r[(size_t) lag + 1];
                            const double off = den < 0.0 ? 0.5 * (r[(size_t) lag - 1] - r[(size_t) lag + 1]) / den : 0.0;
                            hz = rate / (lag + off);
                            break;
                        }
                frames.push_back ({ level, hz });
            }
            double loudest = -200.0;
            for (const auto& f : frames)
                loudest = std::max (loudest, f.level);

            std::vector<NoteAnalysis> notes;
            size_t i = 0;
            while (i < frames.size())
            {
                if (frames[i].hz <= 0.0 || frames[i].level < loudest - 35.0)
                {
                    ++i;
                    continue;
                }
                size_t j = i + 1;
                while (j < frames.size() && frames[j].hz > 0.0 && frames[j].level > loudest - 35.0
                       && std::abs (1200.0 * std::log2 (frames[j].hz / frames[i].hz)) < 60.0)
                    ++j;
                if (j - i >= 20)  // At least 200 ms
                {
                    NoteAnalysis n;
                    n.start = (double) i * (double) hop / rate;
                    n.length = (double) (j - i) * (double) hop / rate;
                    // Pitch and level from the middle 60 %.
                    const size_t a0 = i + (j - i) / 5, a1 = j - (j - i) / 5;
                    std::vector<double> pitches;
                    double levelSum = 0.0;
                    for (size_t k = a0; k < a1; ++k)
                    {
                        pitches.push_back (frames[k].hz);
                        levelSum += frames[k].level;
                    }
                    std::sort (pitches.begin(), pitches.end());
                    n.hz = pitches[pitches.size() / 2];
                    double var = 0.0;
                    for (double p : pitches)
                        var += std::pow (1200.0 * std::log2 (p / n.hz), 2.0);
                    n.wobble = std::sqrt (var / (double) pitches.size());
                    n.levelDb = levelSum / (double) (a1 - a0);
                    const double midi = 69.0 + 12.0 * std::log2 (n.hz / 440.0);
                    n.cents = (midi - std::round (midi)) * 100.0;
                    // Attack: from 10 % to 90 % of the steady level, looking back from the note's start.
                    size_t onset = i;
                    while (onset > 0 && frames[onset - 1].level > n.levelDb - 20.0 && frames[onset - 1].level < frames[onset].level + 0.5)
                        --onset;
                    size_t reach = onset;
                    while (reach < j && frames[reach].level < n.levelDb - 0.9)
                        ++reach;
                    n.attackMs = (double) (reach - onset) * 10.0;

                    // Spectrum of the middle part (Hann, up to 2^15 samples).
                    constexpr int order = 15;
                    const size_t fftSize = (size_t) 1 << order;
                    const size_t from = a0 * hop, to = std::min (x.size(), a1 * hop + window);
                    const size_t length = std::min (fftSize, to - from);
                    std::vector<float> buffer (2 * fftSize, 0.0f);
                    for (size_t k = 0; k < length; ++k)
                        buffer[k] = x[from + k] * (float) (0.5 - 0.5 * std::cos (2.0 * juce::MathConstants<double>::pi * (double) k / (double) length));
                    juce::dsp::FFT fft (order);
                    fft.performFrequencyOnlyForwardTransform (buffer.data());
                    const double binHz = rate / (double) fftSize;
                    auto peakDb = [&] (double hz)
                    {
                        const int lo = (int) (hz * 0.985 / binHz), hi = (int) (hz * 1.015 / binHz) + 1;
                        double peak = 1e-12;
                        for (int b = std::max (1, lo); b <= hi && b < (int) fftSize / 2; ++b)
                            peak = std::max (peak, (double) buffer[(size_t) b]);
                        return 20.0 * std::log10 (peak);
                    };
                    const double h1 = peakDb (n.hz);
                    for (int k = 1; k <= 12; ++k)
                        n.harmonics[(size_t) k] = k * n.hz < rate * 0.45 ? peakDb (k * n.hz) - h1 : -120.0;
                    // Noise: median magnitude in bins away from the harmonics, per band.
                    const double bands[5] = { 1000.0, 2000.0, 4000.0, 8000.0, 12000.0 };
                    for (int band = 0; band < 4; ++band)
                    {
                        std::vector<double> mags;
                        for (int b = (int) (bands[band] / binHz); b < (int) (bands[band + 1] / binHz); ++b)
                        {
                            const double frac = std::fmod (b * binHz / n.hz, 1.0);
                            if (frac > 0.3 && frac < 0.7)
                                mags.push_back (buffer[(size_t) b]);
                        }
                        std::sort (mags.begin(), mags.end());
                        n.noise[(size_t) band] = mags.empty() ? -120.0 : 20.0 * std::log10 (mags[mags.size() / 2] + 1e-12) - h1;
                    }
                    double num = 0.0, den = 0.0;
                    for (int b = 1; b < (int) (8000.0 / binHz); ++b)
                    {
                        const double m = (double) buffer[(size_t) b] * buffer[(size_t) b];
                        num += m * b * binHz;
                        den += m;
                    }
                    n.centroid = num / (den + 1e-30);
                    notes.push_back (n);
                }
                i = j;
            }
            // A recorded scale rises: keep the longest rising run of notes and drop squeaks and cracked notes
            // (a low D's B5 played as 513 Hz, a squeak before the first note). "all" keeps every note (a tune).
            if (! keepAll && notes.size() > 2)
            {
                std::vector<size_t> runLength (notes.size(), 1), previous (notes.size(), notes.size());
                size_t bestEnd = 0;
                for (size_t k = 0; k < notes.size(); ++k)
                {
                    for (size_t m = 0; m < k; ++m)
                        if (notes[m].hz < notes[k].hz * 0.985 && runLength[m] + 1 > runLength[k])
                        {
                            runLength[k] = runLength[m] + 1;
                            previous[k] = m;
                        }
                    if (runLength[k] > runLength[bestEnd])
                        bestEnd = k;
                }
                std::vector<bool> keep (notes.size(), false);
                for (size_t k = bestEnd; k < notes.size(); k = previous[k])
                    keep[k] = true;
                std::vector<NoteAnalysis> rising;
                for (size_t k = 0; k < notes.size(); ++k)
                    if (keep[k])
                        rising.push_back (notes[k]);
                    else
                        std::printf ("  (dropped %s at %.2f s, %.1f Hz: not part of the rising scale)\n", noteName (notes[k].hz).c_str(), notes[k].start, notes[k].hz);
                notes = rising;
            }
            return notes;
        };

        auto print = [] (const char* title, const std::vector<NoteAnalysis>& notes, const std::vector<NoteAnalysis>* reference = nullptr)
        {
            std::printf ("%s\n  note    at(s)  len      Hz  cents wobble  level  attack centroid   H2  H3  H4  H5  H6  H7  H8  H9 H10 |  noise 1-2k 2-4k 4-8k 8-12k\n", title);
            for (const auto& n : notes)
            {
                std::printf ("  %-4s %6.2f %4.2f %8.1f %+5.0f %5.1fc %5.1fdB %5.0fms %6.0fHz ", noteName (n.hz).c_str(), n.start, n.length, n.hz, n.cents, n.wobble, n.levelDb,
                             n.attackMs, n.centroid);
                for (int k = 2; k <= 10; ++k)
                    std::printf ("%4.0f", n.harmonics[(size_t) k]);
                std::printf (" | %10.0f %4.0f %4.0f %5.0f\n", n.noise[0], n.noise[1], n.noise[2], n.noise[3]);
            }
            // Averages per octave, in dB re the fundamental; brightness as the centroid over the fundamental. The
            // second octave starts between the seventh and the octave (1.94 x the first note): at 1.9 x, a C# played
            // 20 cents sharp over a flat bottom note counted as second octave.
            constexpr double kOctaveSplit = 1.94;
            double lowest = 1e9;
            for (const auto& n : notes)
                lowest = std::min (lowest, n.hz);
            for (int octave = 0; octave < 2 && ! notes.empty(); ++octave)
            {
                std::array<double, 6> sum {};
                double bright = 0.0, noise = 0.0;
                int count = 0;
                for (const auto& n : notes)
                    if ((n.hz >= kOctaveSplit * lowest) == (octave == 1) && n.hz < 2.0 * kOctaveSplit * lowest)
                    {
                        for (int k = 2; k <= 5; ++k)
                            sum[(size_t) k] += n.harmonics[(size_t) k];
                        bright += n.centroid / n.hz;
                        noise += n.noise[1];
                        ++count;
                    }
                if (count > 0)
                    std::printf ("  average, octave %d (%d notes): H2 %5.1f  H3 %5.1f  H4 %5.1f  H5 %5.1f   centroid %.2f x f0   noise 2-4k %5.1f\n",
                                 octave + 1, count, sum[2] / count, sum[3] / count, sum[4] / count, sum[5] / count, bright / count, noise / count);
            }
            // Against a recording: the octave averages of H2-H8 over the notes both have (the model also plays C
            // natural, which the recorded scales skip), model minus recording, and the mean size of those differences.
            if (reference == nullptr || reference->empty() || notes.empty())
                return;
            double referenceLowest = 1e9, total = 0.0;
            for (const auto& n : *reference)
                referenceLowest = std::min (referenceLowest, n.hz);
            int octaves = 0;
            for (int octave = 0; octave < 2; ++octave)
            {
                auto average = [octave] (const std::vector<NoteAnalysis>& these, const std::vector<NoteAnalysis>& others, double low, int& count)
                {
                    std::array<double, 9> sum {};
                    count = 0;
                    for (const auto& n : these)
                    {
                        const bool inOther = std::any_of (others.begin(), others.end(), [&n] (const NoteAnalysis& o) { return noteName (o.hz) == noteName (n.hz); });
                        if (! inOther || (n.hz >= kOctaveSplit * low) != (octave == 1) || n.hz >= 2.0 * kOctaveSplit * low)
                            continue;
                        for (int k = 2; k <= 8; ++k)
                            sum[(size_t) k] += n.harmonics[(size_t) k];
                        ++count;
                    }
                    for (auto& v : sum)
                        v /= std::max (1, count);
                    return sum;
                };
                int count = 0, referenceCount = 0;
                const auto mine = average (notes, *reference, lowest, count);
                const auto theirs = average (*reference, notes, referenceLowest, referenceCount);
                if (count == 0 || referenceCount == 0)
                    continue;
                std::printf ("  minus the recording, octave %d (%d notes both have):", octave + 1, count);
                double size = 0.0;
                for (int k = 2; k <= 8; ++k)
                {
                    std::printf ("  H%d %+5.1f", k, mine[(size_t) k] - theirs[(size_t) k]);
                    size += std::abs (mine[(size_t) k] - theirs[(size_t) k]) / 7.0;
                }
                std::printf ("   mean size %.1f dB\n", size);
                total += size;
                ++octaves;
            }
            if (octaves == 2)
                std::printf ("  both octaves: %.1f dB\n", total / 2.0);
        };

        juce::AudioFormatManager formats;
        formats.registerBasicFormats();
        const juce::File file = juce::File::getCurrentWorkingDirectory().getChildFile (juce::String::fromUTF8 (argv[2]));
        std::unique_ptr<juce::AudioFormatReader> reader (formats.createReaderFor (file));
        if (reader == nullptr)
        {
            std::printf ("Can't read %s\n", argv[2]);
            return 1;
        }
        juce::AudioBuffer<float> audio ((int) reader->numChannels, (int) reader->lengthInSamples);
        reader->read (&audio, 0, (int) reader->lengthInSamples, 0, true, true);
        std::vector<float> recorded (audio.getReadPointer (0), audio.getReadPointer (0) + audio.getNumSamples());
        const auto recordedNotes = analyse (recorded, reader->sampleRate);
        print ((file.getFileName() + " (recording)").toRawUTF8(), recordedNotes);

        if (argc > 3 && juce::String (argv[3]) != "all")
        {
            const auto index = (size_t) presetArg (argv[3]);
            auto g = presets()[index];
            auto voicing = presetVoicing (index);
            windwayArgs (argc, argv, 4, g);
            jetVoicingArgs (argc, argv, 4, voicing);
            voicing.vortexLoss *= vortexArg;
            if (geometryArgs && ! tuneToScale (g, lowestNote (g), true))
                std::printf ("(retuned for the new fipple: not every tuned note reached)\n");
            const double rate = reader->sampleRate;
            // blow=recorded: each note as sharp or flat as the recording has it (so about as hard as the player blew)
            // instead of in tune. Without it the model's upper first-octave notes are blown harder than its bottom
            // second-octave ones, which no player does.
            std::map<std::string, float> recordedCents;
            bool blowAsRecorded = false;
            for (int i = 4; i < argc; ++i)
                blowAsRecorded = blowAsRecorded || juce::String (argv[i]) == "blow=recorded";
            for (const auto& n : recordedNotes)
                recordedCents[noteName (n.hz)] = (float) n.cents;
            auto steps = planScale (g, voicing, lowestNote (g), 21, blowAsRecorded ? &recordedCents : nullptr);  // D up to B in the second octave, as the recordings
            for (const auto& s : steps)
                std::printf ("%s %.0f Pa  ", s.name.c_str(), s.pressure);
            std::printf ("\n");
            std::vector<float> modelOut;
            playScale (g, voicing, steps, rate, &modelOut);
            print ((g.name + " (model, scale at the in-tune pressures)").c_str(), analyse (modelOut, rate), &recordedNotes);
            saveWavArg (argc, argv, "model-scale", modelOut, rate);
        }
        return 0;
    }

    if (mode == "replay")  // replay <recording.csv> [from=<s>] [to=<s>] [st=] [outmax=<Pa>] [wav=<prefix>]: a recorded session through the model
    {
        if (argc < 3)
        {
            std::printf ("replay <recording.csv> [from=<s>] [to=<s>] [wav=<prefix>]\n");
            return 1;
        }
        const juce::File file (juce::File::getCurrentWorkingDirectory().getChildFile (argv[2]));
        double from = 0.0, to = 1.0e9;
        for (int i = 3; i < argc; ++i)
        {
            const juce::String arg (argv[i]);
            if (arg.startsWith ("from=")) from = arg.fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
            if (arg.startsWith ("to=")) to = arg.fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
        }
        float strouhalOverride = 0.0f, outputMaxOverride = 0.0f;  // st=, outmax=<Pa>: try other settings on the same playing
        bool snapHoles = false;  // snap=1: every hole fully open or closed (at half), to hear what partial holes add
        float replayEdgeNoise = 1.0f, replayWobble = 1.0f;  // edgenoise=, wobble=: the breath noise's two paths
        float pulsingOverride = -1.0f;  // pulsing=<0-1>: how much the edge noise comes in bursts locked to the tone
        for (int i = 3; i < argc; ++i)
        {
            const juce::String arg (argv[i]);
            if (arg.startsWith ("snap=")) snapHoles = arg.fromFirstOccurrenceOf ("=", false, false).getIntValue() != 0;
            if (arg.startsWith ("pulsing=")) pulsingOverride = arg.fromFirstOccurrenceOf ("=", false, false).getFloatValue();
            if (arg.startsWith ("edgenoise=")) replayEdgeNoise = arg.fromFirstOccurrenceOf ("=", false, false).getFloatValue();
            if (arg.startsWith ("wobble=")) replayWobble = arg.fromFirstOccurrenceOf ("=", false, false).getFloatValue();
            if (arg.startsWith ("st=")) strouhalOverride = arg.fromFirstOccurrenceOf ("=", false, false).getFloatValue();
            if (arg.startsWith ("outmax=")) outputMaxOverride = arg.fromFirstOccurrenceOf ("=", false, false).getFloatValue();
        }

        // Header: instrument, sensor settings, calibration.
        juce::StringArray lines;
        file.readLines (lines);
        Instrument instrument;
        response::Breath breath;
        response::Hole holes;
        std::array<int, 9> baseline {}, covered {};
        int ambient = 0;
        double pascalPerCount = 1.66;
        struct Frame { double ms; std::array<int, 9> h; int pressure; int flags; };
        std::vector<Frame> frames;
        for (const auto& line : lines)
        {
            if (line.startsWith ("# instrument "))
            {
                std::string error;
                if (auto parsed = fromJson (line.fromFirstOccurrenceOf ("# instrument ", false, false).toStdString(), error))
                    instrument = *parsed;
                else
                    std::printf ("instrument: %s\n", error.c_str());
            }
            else if (line.startsWith ("# sensors "))
            {
                const auto o = juce::JSON::parse (line.fromFirstOccurrenceOf ("# sensors ", false, false));
                auto get = [&] (const char* key, float& v) { if (o.hasProperty (key)) v = (float) (double) o[key]; };
                get ("breathInputMin_Pa", breath.inputMin); get ("breathInputMax_Pa", breath.inputMax);
                get ("breathCurve", breath.curve); get ("breathOutputMax_Pa", breath.outputMax);
                get ("holeOpenBelow", holes.openBelow); get ("holeClosedAt", holes.closedAt); get ("holeCurve", holes.curve);
                get ("holeCentre", holes.centre); get ("holeFingerRange_mm", holes.fingerRange);
                if (o.hasProperty ("holeSCurve")) holes.sCurve = (bool) o["holeSCurve"];
                if (o.hasProperty ("holeFingerHeight")) holes.fingerHeight = (bool) o["holeFingerHeight"];
            }
            else if (line.startsWith ("# calibration "))
            {
                const auto t = juce::StringArray::fromTokens (line, " ", "");
                for (int i = 0; i < 9; ++i)
                {
                    baseline[(size_t) i] = t[3 + i].getIntValue();
                    covered[(size_t) i] = t[13 + i].getIntValue();
                }
                ambient = t[23].getIntValue();
                pascalPerCount = t[25].getDoubleValue();
            }
            else if (! line.startsWith ("#") && ! line.startsWith ("device_ms") && line.isNotEmpty())
            {
                const auto t = juce::StringArray::fromTokens (line, ",", "");
                Frame f;
                f.ms = t[0].getDoubleValue();
                for (int i = 0; i < 9; ++i)
                    f.h[(size_t) i] = t[3 + i].getIntValue();
                f.pressure = t[12].getIntValue();
                f.flags = t[13].getIntValue();
                frames.push_back (f);
            }
        }
        if (frames.empty())
            return 1;
        for (int i = 3; i < argc; ++i)  // preset=<name>: a built-in preset's geometry and voicing instead of the recorded instrument
            if (juce::String (argv[i]).startsWith ("preset="))
            {
                const auto index = (size_t) presetArg (juce::String (argv[i]).fromFirstOccurrenceOf ("=", false, false).toRawUTF8());
                instrument.geometry = presets()[index];
                instrument.voicing = presetVoicing (index);
            }
        if (strouhalOverride > 0.0f) instrument.voicing.jetStrouhal = strouhalOverride;
        jetVoicingArgs (argc, argv, 3, instrument.voicing);  // noise=, gain=, spread= ...: other voicings on the same playing
        windwayArgs (argc, argv, 3, instrument.geometry);
        instrument.voicing.vortexLoss *= vortexArg;  // vortex= scales the preset's, as in the other checks
        instrument.voicing.windwayMass *= windwayMass;  // mass=, friction= scale the recorded voicing's
        instrument.voicing.windwayFriction *= windwayFriction;
        if (outputMaxOverride > 0.0f) breath.outputMax = outputMaxOverride;
        const auto& g = instrument.geometry;
        std::printf ("Jet Strouhal %.3f, breath output max %.0f Pa.\n", instrument.voicing.jetStrouhal, breath.outputMax);
        std::printf ("%s: %d frames, %.1f s. Hole response: %s; breath %g-%g Pa -> %g Pa (curve %g).\n",
                     g.name.c_str(), (int) frames.size(), (frames.back().ms - frames.front().ms) / 1000.0,
                     holes.fingerHeight ? "finger height" : holes.sCurve ? "S-curve" : "power curve", breath.inputMin, breath.inputMax,
                     breath.outputMax, breath.curve);

        // The app's mapping (Player::controlsFromFrame).
        auto controlsFor = [&] (const Frame& f)
        {
            Controls c;
            for (int hole = 0; hole < kNumHoles; ++hole)
            {
                const auto sensor = (size_t) kSensorForHole[(size_t) hole];
                const float span = (float) std::max (1, covered[sensor] - baseline[sensor]);
                const float coverage = (float) (f.h[sensor] - baseline[sensor]) / span;
                const bool used = g.holes[(size_t) hole].enabled;
                const response::FingerHole fh { used ? (float) (0.5 * g.holes[(size_t) hole].diameter) : 0.0f,
                                                used ? (float) g.holeEffectiveLength (hole) : 0.0f };
                c.openness[(size_t) hole] = 1.0f - holes.closedness (coverage, fh);
                if (snapHoles)
                    c.openness[(size_t) hole] = c.openness[(size_t) hole] < 0.5f ? 0.0f : 1.0f;
            }
            const float bellSpan = (float) std::max (1, covered[(size_t) kBellSensor] - baseline[(size_t) kBellSensor]);
            c.footOpenness = 1.0f - holes.closedness ((float) (f.h[(size_t) kBellSensor] - baseline[(size_t) kBellSensor]) / bellSpan);
            c.mouthPressure = breath.map (std::max (0.0f, (float) ((f.pressure - ambient) * pascalPerCount)));
            return c;
        };

        // Render, one frame at a time with its real spacing.
        double rate = 48000.0;  // rate=<Hz>: the device rate (the model runs at twice it below 88.2 kHz)
        for (int i = 3; i < argc; ++i)
            if (juce::String (argv[i]).startsWith ("rate="))
                rate = juce::String (argv[i]).fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
        WhistleModel model;
        applyTestArgs (model);
        model.setGeometry (g);
        model.prepare (rate);
        model.setVoicing (instrument.voicing);
        if (pulsingOverride >= 0.0f)
            model.noisePulsing = pulsingOverride;
        model.testEdgeNoise = replayEdgeNoise;
        model.testJetWobble = replayWobble;
        std::vector<float> out;
        std::vector<Controls> controlsAt;  // Per output sample... too big; per frame instead
        std::vector<size_t> frameStart;
        // Finger landings, as Player::controlsFromFrame finds them (taps and body knocks; taps=0 leaves them out).
        bool replayTaps = true;
        for (int i = 3; i < argc; ++i)
            if (juce::String (argv[i]).startsWith ("taps="))
                replayTaps = juce::String (argv[i]).fromFirstOccurrenceOf ("=", false, false).getIntValue() != 0;
        std::array<std::array<float, 4>, kNumHoles> fingerHeights {};
        std::array<bool, kNumHoles> fingerArmed {};
        double frameInterval = 0.002;  // s, smoothed as the app does
        int landings = 0;
        for (size_t i = 0; i < frames.size(); ++i)
        {
            const double interval = i + 1 < frames.size() ? (frames[i + 1].ms - frames[i].ms) / 1000.0 : 0.002;
            if (i > 0)
                frameInterval += 0.1 * (std::clamp ((frames[i].ms - frames[i - 1].ms) / 1000.0, 0.0005, 0.02) - frameInterval);
            const auto c = controlsFor (frames[i]);
            if (replayTaps && (frames[i].flags & 0x01) != 0)
                for (int hole = 0; hole < kNumHoles; ++hole)
                {
                    if (! g.holes[(size_t) hole].enabled)
                        continue;
                    const auto sensor = (size_t) kSensorForHole[(size_t) hole];
                    const float span = (float) std::max (1, covered[sensor] - baseline[sensor]);
                    const float coverage = (float) (frames[i].h[sensor] - baseline[sensor]) / span;
                    const float x = std::clamp (coverage / std::max (0.1f, holes.closedAt), 0.02f, 1.0f);
                    const float height = holes.fingerRange * 0.001f * (1.0f / std::sqrt (x) - 1.0f);
                    auto& past = fingerHeights[(size_t) hole];
                    if (x < 0.7f)
                        fingerArmed[(size_t) hole] = true;
                    else if (x >= 0.95f && fingerArmed[(size_t) hole])
                    {
                        fingerArmed[(size_t) hole] = false;
                        const float speed = std::min (2.0f, (past[2] - height) / (3.0f * (float) frameInterval));
                        if (std::getenv ("WHISTLECHECK_TAPS") != nullptr)
                            std::printf ("land %.3f s hole %d speed %.2f m/s\n", (frames[i].ms - frames.front().ms) / 1000.0, hole, speed);
                        model.fingerLands (hole, speed);
                        ++landings;
                    }
                    past = { height, past[0], past[1], past[2] };
                }
            model.setControls (c, std::clamp (interval, 0.0005, 0.004));
            const int n = std::max (1, (int) std::lround (std::clamp (interval, 0.0, 0.05) * rate));
            frameStart.push_back (out.size());
            controlsAt.push_back (c);
            out.resize (out.size() + (size_t) n, 0.0f);
            model.render (out.data() + out.size() - (size_t) n, n);
        }
        saveWavArg (argc, argv, "replay", out, rate);
        if (replayTaps)
            std::printf ("Finger landings played: %d\n", landings);

        // Pitch every 5 ms (from the last 20 ms), and the fingering, for the frames between from and to: lines where
        // the fingering changes, plus 40 ms after each change.
        auto pattern = [&] (const Controls& c)
        {
            std::string p;
            for (int hole = 0; hole < kNumHoles; ++hole)
                p += ! g.holes[(size_t) hole].enabled ? '-' : c.openness[(size_t) hole] < 0.1f ? 'x' : c.openness[(size_t) hole] > 0.9f ? 'o' : 'h';
            return p;
        };
        auto shortPitch = [&] (size_t end)  // Normalised autocorrelation over the last 15 ms, 250-3000 Hz
        {
            const auto window = (size_t) (0.015 * rate);
            const int minLag = (int) (rate / 3000.0), maxLag = (int) (rate / 250.0);
            if (end < window + (size_t) maxLag + 2)
                return 0.0;
            const size_t start = end - window - (size_t) maxLag - 1;
            std::vector<double> r ((size_t) maxLag + 2, 0.0);
            double best = 0.0;
            for (int lag = minLag; lag <= maxLag + 1; ++lag)
            {
                double sum = 0.0, e1 = 0.0, e2 = 0.0;
                for (size_t i = 0; i < window; ++i)
                {
                    const double a = out[start + i], b = out[start + i + (size_t) lag];
                    sum += a * b;
                    e1 += a * a;
                    e2 += b * b;
                }
                r[(size_t) lag] = sum / std::sqrt (e1 * e2 + 1e-30);
                if (lag <= maxLag)
                    best = std::max (best, r[(size_t) lag]);
            }
            if (best < 0.6)
                return 0.0;
            for (int lag = minLag + 1; lag <= maxLag; ++lag)
                if (r[(size_t) lag] >= 0.9 * best && r[(size_t) lag] >= r[(size_t) lag - 1] && r[(size_t) lag] >= r[(size_t) lag + 1])
                    return rate / lag;
            return 0.0;
        };
        std::printf ("\n    time    breath   holes      pitch           level\n");
        std::string last;
        double showUntil = -1.0;
        for (size_t i = 0; i < frames.size(); ++i)
        {
            const double t = (frames[i].ms - frames.front().ms) / 1000.0;
            if (t < from || t > to)
                continue;
            const auto p = pattern (controlsAt[i]);
            if (p != last)
                showUntil = t + 0.04;
            const bool show = t <= showUntil && (p != last || i % 3 == 0);
            last = p;
            if (! show)
                continue;
            const size_t end = i + 1 < frameStart.size() ? frameStart[i + 1] : out.size();
            const double f = shortPitch (end);
            std::printf ("  %7.3f  %6.0f Pa  %s  %s  %+5.1f dB\n", t, controlsAt[i].mouthPressure, p.c_str(),
                         f > 0.0 ? (juce::String (f, 0) + " Hz " + noteName (f)).paddedRight (' ', 14).toRawUTF8() : "-             ",
                         levelDb (out, end - std::min<size_t> (end, 480), end));
        }
        return 0;
    }

    if (mode == "plops")  // plops [preset] [p=<Pa>]: bursts at quick hole changes in 0.8-6 kHz, with and without the gap resistance
    {
        const auto index = (size_t) (argc > 2 ? presetArg (argv[2]) : 0);
        const auto& g = presets()[index];
        double pressure = 700.0;
        for (int i = 3; i < argc; ++i)
            if (juce::String (argv[i]).startsWith ("p="))
                pressure = juce::String (argv[i]).fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
        std::printf ("%s at %.0f Pa, breath noise off. One hole opened or closed over 3 ms along an S-shaped path (as\n"
                     "fingers do: slow at both ends). Level in 0.8-6 kHz in 1 ms windows, from the change to 15 ms after,\n"
                     "above the louder of the two notes' steady levels in that band (dB; > 0 is a burst), without and with\n"
                     "the finger gap's viscous resistance.\n\n", g.name.c_str(), pressure);
        constexpr double rate = 48000.0;
        auto bandpass = [] (const std::vector<float>& x)
        {
            juce::dsp::IIR::Filter<float> h1, h2, l1, l2;
            h1.coefficients = h2.coefficients = juce::dsp::IIR::Coefficients<float>::makeHighPass (rate, 800.0);
            l1.coefficients = l2.coefficients = juce::dsp::IIR::Coefficients<float>::makeLowPass (rate, 6000.0);
            std::vector<float> y (x.size());
            for (size_t i = 0; i < x.size(); ++i)
                y[i] = l2.processSample (l1.processSample (h2.processSample (h1.processSample (x[i]))));
            return y;
        };
        auto v = presetVoicing (index);
        v.breathNoise = 0.0f;
        const auto low = lowRegister (g);
        for (size_t k = 0; k + 1 < low.size(); ++k)
            for (int direction = 0; direction < 2; ++direction)
            {
                const auto& from = low[k + (size_t) direction];
                const auto& to = low[k + 1 - (size_t) direction];
                const auto a = from.openness (g), b = to.openness (g);
                std::printf ("  %-5s -> %-5s", from.name, to.name);
                for (bool gapResistance : { false, true })
                {
                    WhistleModel model;
                    applyTestArgs (model);
                    model.setGeometry (g);
                    model.prepare (rate);
                    model.setVoicing (v);
                    model.fingerGapDamping = gapResistance ? 1.0f : 0.0f;
                    std::vector<float> out ((size_t) (0.7 * rate), 0.0f);
                    const int block = 16;  // Fine control steps, so the S-path is followed closely
                    for (int start = 0; start < (int) out.size(); start += block)
                    {
                        const double t = start / rate;
                        const double x = std::clamp ((t - 0.4) / 0.003, 0.0, 1.0);
                        const double share = x * x * (3.0 - 2.0 * x);  // Smoothstep
                        Controls controls;
                        for (int i = 0; i < kNumHoles; ++i)
                            controls.openness[(size_t) i] = (float) (a.holes[(size_t) i] + share * (b.holes[(size_t) i] - a.holes[(size_t) i]));
                        controls.footOpenness = (float) a.foot;
                        controls.mouthPressure = (float) (pressure * std::min (1.0, t / 0.04));
                        model.setControls (controls, block / rate);
                        model.render (out.data() + start, std::min (block, (int) out.size() - start));
                    }
                    const auto band = bandpass (out);
                    const double before = levelDb (band, (size_t) (0.3 * rate), (size_t) (0.39 * rate));
                    const double after = levelDb (band, (size_t) (0.6 * rate), (size_t) (0.69 * rate));
                    double peak = -1.0e9;
                    for (int t = 0; t < 15; ++t)
                    {
                        const auto at = (size_t) ((0.4 + t * 0.001) * rate);
                        peak = std::max (peak, levelDb (band, at, at + (size_t) (0.001 * rate)) - std::max (before, after));
                    }
                    std::printf ("   %s %+5.1f dB", gapResistance ? "with gap:" : "without:", peak);
                }
                std::printf ("\n");
            }
        return 0;
    }

    if (mode == "clicks")  // clicks [preset] [p=<Pa>] [ms=<ramp>]: broadband bursts (clicks) at fingering changes
    {
        const auto index = (size_t) (argc > 2 ? presetArg (argv[2]) : 0);
        auto g = presets()[index];
        windwayArgs (argc, argv, 3, g);
        double pressure = 700.0, rampMs = 4.0;
        for (int i = 3; i < argc; ++i)
        {
            const juce::String arg (argv[i]);
            if (arg.startsWith ("p=")) pressure = arg.fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
            if (arg.startsWith ("ms=")) rampMs = arg.fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
        }
        std::printf ("%s at %.0f Pa, fingering changed over %.0f ms at t = 0: level above 5 kHz in 1 ms windows, dB\n"
                     "relative to the same band in the steady old note; breath noise off (so it's only the tone).\n\n",
                     g.name.c_str(), pressure, rampMs);
        constexpr double rate = 48000.0;
        // Two-pole highpass at 5 kHz.
        auto highpass = [] (const std::vector<float>& x)
        {
            juce::dsp::IIR::Filter<float> f1, f2;
            f1.coefficients = f2.coefficients = juce::dsp::IIR::Coefficients<float>::makeHighPass (rate, 5000.0);
            std::vector<float> y (x.size());
            for (size_t i = 0; i < x.size(); ++i)
                y[i] = f2.processSample (f1.processSample (x[i]));
            return y;
        };
        auto v = presetVoicing (index);
        v.breathNoise = 0.0f;
        const auto low = lowRegister (g);
        std::printf ("                ");
        for (int t = -2; t <= 12; ++t)
            std::printf (" %+3dms", t);
        std::printf ("   peak\n");
        for (size_t k = 0; k + 1 < low.size(); ++k)
            for (int direction = 0; direction < 2; ++direction)
            {
                const auto& from = low[k + (size_t) direction];
                const auto& to = low[k + 1 - (size_t) direction];
                const auto a = from.openness (g), b = to.openness (g);
                WhistleModel model;
                applyTestArgs (model);
                model.setGeometry (g);
                model.prepare (rate);
                model.setVoicing (v);
                std::vector<float> out ((size_t) (0.5 * rate), 0.0f);
                const int block = (int) (rate * 0.002);
                for (int start = 0; start < (int) out.size(); start += block)
                {
                    const double t = start / rate;
                    const double share = std::clamp ((t - 0.4) / (rampMs * 0.001), 0.0, 1.0);
                    Controls controls;
                    for (int i = 0; i < kNumHoles; ++i)
                        controls.openness[(size_t) i] = (float) (a.holes[(size_t) i] + share * (b.holes[(size_t) i] - a.holes[(size_t) i]));
                    controls.footOpenness = (float) a.foot;
                    controls.mouthPressure = (float) (pressure * std::min (1.0, t / 0.04));
                    model.setControls (controls);
                    model.render (out.data() + start, std::min (block, (int) out.size() - start));
                }
                const auto hp = highpass (out);
                const double steady = levelDb (hp, (size_t) (0.3 * rate), (size_t) (0.39 * rate));
                std::printf ("  %-5s -> %-5s", from.name, to.name);
                double peak = -1.0e9;
                for (int t = -2; t <= 12; ++t)
                {
                    const auto at = (size_t) ((0.4 + t * 0.001) * rate);
                    const double l = levelDb (hp, at, at + (size_t) (0.001 * rate)) - steady;
                    peak = std::max (peak, l);
                    std::printf (" %+5.0f", l);
                }
                std::printf ("   %+4.0f\n", peak);
            }
        return 0;
    }

    if (mode == "glide")  // glide [preset] [p=<Pa>] [ms=<ramp>] [vortex=]: level and pitch while one hole opens or closes gradually
    {
        const auto index = (size_t) (argc > 2 ? presetArg (argv[2]) : 0);
        auto g = presets()[index];
        instrumentGeometryArg (argc, argv, 3, g);
        windwayArgs (argc, argv, 3, g);
        auto voicing = presetVoicing (index);
        instrumentVoicingArg (argc, argv, 3, voicing);
        windwayNoiseArg (argc, argv, voicing);
        jetVoicingArgs (argc, argv, 3, voicing);
        double pressure = 600.0, rampMs = 10.0;
        for (int i = 3; i < argc; ++i)
        {
            const juce::String arg (argv[i]);
            if (arg.startsWith ("p=")) pressure = arg.fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
            if (arg.startsWith ("ms=")) rampMs = arg.fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
        }
        std::printf ("%s at %.0f Pa: fingering changed over %.0f ms (openness ramped, frames every 2 ms). Level in 2 ms windows\n"
                     "relative to the old note (dB), from 4 ms before to 30 ms after the start; then the lowest level and any\n"
                     "period between zero crossings far from both notes (a chirp: another register or a glitch).\n\n",
                     g.name.c_str(), pressure, rampMs);
        constexpr double rate = 48000.0;
        const auto low = lowRegister (g);
        for (size_t k = 0; k + 1 < low.size(); ++k)
        {
            for (int direction = 0; direction < 2; ++direction)
            {
                const auto& from = low[k + (size_t) direction];
                const auto& to = low[k + 1 - (size_t) direction];
                const auto a = from.openness (g), b = to.openness (g);
                WhistleModel model;
                applyTestArgs (model);
                model.setGeometry (g);
                model.prepare (rate);
                model.setVoicing (voicing);
                model.vortexLoss = voicing.vortexLoss * vortexArg;  // vortex= scales the preset's
                std::vector<float> out ((size_t) (0.55 * rate), 0.0f);
                const int block = (int) (rate * 0.002);
                for (int start = 0; start < (int) out.size(); start += block)
                {
                    const double t = start / rate;
                    const double share = std::clamp ((t - 0.4) / (rampMs * 0.001), 0.0, 1.0);
                    Controls controls;
                    for (int i = 0; i < kNumHoles; ++i)
                        controls.openness[(size_t) i] = (float) (a.holes[(size_t) i] + share * (b.holes[(size_t) i] - a.holes[(size_t) i]));
                    controls.footOpenness = (float) a.foot;
                    controls.mouthPressure = (float) (pressure * std::min (1.0, t / 0.04));
                    model.setControls (controls);
                    model.render (out.data() + start, std::min (block, (int) out.size() - start));
                }
                const double before = levelDb (out, (size_t) (0.35 * rate), (size_t) (0.4 * rate));
                std::printf ("  %-5s -> %-5s", from.name, to.name);
                double lowest = 0.0;
                for (double t = -0.004; t < 0.030; t += 0.002)
                {
                    const double l = levelDb (out, (size_t) ((0.4 + t) * rate), (size_t) ((0.402 + t) * rate)) - before;
                    lowest = std::min (lowest, l);
                    std::printf (" %+3.0f", l);
                }
                // Periods far (> 150 cents) from both notes' periods.
                double fa = 0.0, fb = 0.0, clarity = 0.0;
                fa = measurePitch (std::vector<float> (out.begin(), out.begin() + (long) (0.4 * rate)), rate, clarity);
                fb = measurePitch (out, rate, clarity);
                int odd = 0;
                double last = -1.0;
                const auto band = rawCrossings || fa <= 0.0 || fb <= 0.0 ? out : belowCutoff (out, rate, 1.5 * std::min (fa, fb));
                for (size_t i = (size_t) (0.4 * rate); i + 1 < (size_t) (0.45 * rate); ++i)
                    if (band[i] < 0.0f && band[i + 1] >= 0.0f)
                    {
                        const double t = (double) i / rate;
                        if (last > 0.0 && fa > 0.0 && fb > 0.0)
                        {
                            const double f = 1.0 / (t - last);
                            if (std::abs (1200.0 * std::log2 (f / fa)) > 150.0 && std::abs (1200.0 * std::log2 (f / fb)) > 150.0)
                                ++odd;
                        }
                        last = t;
                    }
                std::printf ("   lowest %+3.0f dB, odd periods %d\n", lowest, odd);
            }
        }
        return 0;
    }

    if (mode == "grid")  // grid [preset] <hole a> <hole b> <note> <note>: two notes' tuning over two holes' sizes (positions retuned)
    {
        const auto index = (size_t) presetArg (argv[2]);
        auto g = presets()[index];
        const int a = juce::String (argv[3]).getIntValue(), b = juce::String (argv[4]).getIntValue();
        const auto& chart = chartFor (g.chart);
        const ChartFingering* notes[2] {};
        for (const auto& c : chart)
            for (int k = 0; k < 2; ++k)
                if (juce::String (c.name) == juce::String (argv[5 + k]))
                    notes[k] = &c;
        if (notes[0] == nullptr || notes[1] == nullptr)
            return 1;
        std::printf ("%s and %s (cents) over %s (rows) and %s (columns) sizes, x of now\n       ", notes[0]->name, notes[1]->name, kHoleNames[(size_t) a], kHoleNames[(size_t) b]);
        const double scales[] = { 0.7, 0.8, 0.9, 1.0, 1.1, 1.2, 1.3 };
        for (double sb : scales) std::printf ("   x%.1f     ", sb);
        std::printf ("\n");
        for (double sa : scales)
        {
            std::printf ("  x%.1f ", sa);
            for (double sb : scales)
            {
                auto t = g;
                t.holes[(size_t) a].diameter *= sa;
                t.holes[(size_t) b].diameter *= sb;
                if (! tuneToScale (t, lowestNote (g), false))
                    std::printf ("     -      ");
                else
                    std::printf ("  %+4.0f/%+4.0f ", predictedCents (t, *notes[0], lowestNote (g)), predictedCents (t, *notes[1], lowestNote (g)));
            }
            std::printf ("\n");
        }
        return 0;
    }

    if (mode == "tunetry")  // tunetry [preset] [top=<mm>] [foot=<mm>]: tune with hole sizes (bore changed), every chart note's tuning
    {
        const auto index = (size_t) (argc > 2 ? presetArg (argv[2]) : 0);
        auto g = presets()[index];
        for (int i = 3; i < argc; ++i)
        {
            const juce::String arg (argv[i]);
            const double value = arg.fromFirstOccurrenceOf ("=", false, false).getDoubleValue() * 0.001;
            if (arg.startsWith ("top=")) g.boreDiameterTop = value;
            if (arg.startsWith ("foot=")) g.boreDiameterFoot = value;
        }
        const bool ok = tuneToScale (g, lowestNote (g), true);
        std::printf ("%s, bore %.1f -> %.1f mm: %s\n ", g.name.c_str(), g.boreDiameterTop * 1000.0, g.boreDiameterFoot * 1000.0, ok ? "tuned" : "NOT ALL IN TUNE");
        for (const auto& c : chartFor (g.chart))
            std::printf (" %s %+.0f", c.name, predictedCents (g, c, lowestNote (g)));
        std::printf ("\n  sizes (mm):");
        for (const auto& h : g.holes)
            std::printf (" %.2f", h.diameter * 1000.0);
        std::printf ("\n");
        return 0;
    }

    if (mode == "sizes")  // sizes [preset]: how each hole's size moves the upper notes (positions retuned), in cents per +10 %
    {
        const auto index = (size_t) (argc > 2 ? presetArg (argv[2]) : 0);
        auto g = presets()[index];
        const double lowest = lowestNote (g);
        tuneToScale (g, lowest, false);
        const auto& chart = chartFor (g.chart);
        std::printf ("%s: cents each chart note moves when one hole is made 10 %% wider (positions retuned)\n  %-9s now  ", g.name.c_str(), "note");
        for (int h = 0; h < kNumHoles; ++h)
            if (g.holes[(size_t) h].enabled)
                std::printf ("%6s", kHoleNames[(size_t) h]);
        std::printf ("\n");
        std::vector<std::vector<double>> moves (chart.size());
        for (int h = 0; h < kNumHoles; ++h)
        {
            if (! g.holes[(size_t) h].enabled)
                continue;
            auto wider = g;
            wider.holes[(size_t) h].diameter *= 1.1;
            const bool ok = tuneToScale (wider, lowest, false);
            for (size_t k = 0; k < chart.size(); ++k)
                moves[k].push_back (ok ? predictedCents (wider, chart[k], lowest) - predictedCents (g, chart[k], lowest) : 999.0);
        }
        for (size_t k = 0; k < chart.size(); ++k)
        {
            std::printf ("  %-9s %+4.0f  ", chart[k].name, predictedCents (g, chart[k], lowest));
            for (double m : moves[k])
                std::printf ("%+6.1f", m);
            std::printf ("\n");
        }
        return 0;
    }

    if (mode == "jitter")  // jitter [preset] [fingering] [p=<Pa>]: breath-sensor noise (new reading every 2 ms) against tone and noise
    {
        const auto index = (size_t) (argc > 2 ? presetArg (argv[2]) : 0);
        auto g = presets()[index];
        auto voicing = presetVoicing (index);
        int which = 0;
        double pressure = 170.0;
        for (int i = 3; i < argc; ++i)
        {
            const juce::String arg (argv[i]);
            if (arg.containsOnly ("0123456789")) which = arg.getIntValue();
            if (arg.startsWith ("p=")) pressure = arg.fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
        }
        jetVoicingArgs (argc, argv, 3, voicing);
        const auto fingerings = lowRegister (g);
        const auto& c = fingerings[(size_t) juce::jlimit (0, (int) fingerings.size() - 1, which)];
        std::printf ("%s, %s at %.0f Pa: breath reading noise (stdev, Pa at the model, a new reading every 2 ms, ramped)\n"
                     "  noise      level   between the harmonics, 0.3-4 kHz (dB re the tone)   pitch wobble\n", g.name.c_str(), c.holePattern (g).c_str(), pressure);
        constexpr double rate = 48000.0;
        for (double sigma : { 0.0, 1.0, 3.0, 6.0, 12.0 })
        {
            WhistleModel model;
            applyTestArgs (model);
            model.setGeometry (g);
            model.prepare (rate);
            model.setVoicing (voicing);
            std::mt19937 rng (7);
            std::normal_distribution<double> gauss (0.0, 1.0);
            auto controls = controlsFor (c.openness (g));
            std::vector<float> out ((size_t) (1.2 * rate), 0.0f);
            const int block = (int) (rate * 0.002);
            for (int start = 0; start < (int) out.size(); start += block)
            {
                const double ramp = std::min (1.0, start / (rate * 0.04));
                controls.mouthPressure = (float) std::max (0.0, pressure * ramp + (ramp >= 1.0 ? sigma * gauss (rng) : 0.0));
                model.setControls (controls);
                model.render (out.data() + start, std::min (block, (int) out.size() - start));
            }
            const std::vector<float> tail (out.end() - (long) (0.8 * rate), out.end());
            double clarity = 0.0;
            const double f0 = measurePitch (tail, rate, clarity);
            // Power spectrum (Hann, 8192) averaged; tone = bins within 15 Hz of a harmonic, noise = the rest in 0.3-4 kHz.
            constexpr int n = 8192;
            double tone = 0.0, between = 0.0;
            for (size_t from = 0; from + n <= tail.size(); from += n / 2)
            {
                std::vector<std::complex<double>> x (n);
                for (int i = 0; i < n; ++i)
                    x[(size_t) i] = tail[from + (size_t) i] * (0.5 - 0.5 * std::cos (2.0 * juce::MathConstants<double>::pi * i / n));
                for (int k = (int) (300.0 * n / rate); k < (int) (4000.0 * n / rate); ++k)
                {
                    std::complex<double> sum = 0.0;
                    for (int i = 0; i < n; i += 1)
                        sum += x[(size_t) i] * std::polar (1.0, -2.0 * juce::MathConstants<double>::pi * k * i / n);
                    const double power = std::norm (sum), hz = k * rate / n;
                    const double h = f0 > 0.0 ? hz / f0 : 0.0;
                    if (f0 > 0.0 && std::abs (h - std::round (h)) * f0 < 15.0) tone += power;
                    else between += power;
                }
            }
            // Pitch wobble: zero-crossing periods' spread
            std::vector<double> periods;
            double last = -1.0;
            for (size_t i = 1; i < tail.size(); ++i)
                if (tail[i - 1] < 0.0f && tail[i] >= 0.0f)
                {
                    const double t = (double) i - 1.0 + tail[i - 1] / (tail[i - 1] - tail[i]);
                    if (last >= 0.0) periods.push_back (t - last);
                    last = t;
                }
            double mean = 0.0, var = 0.0;
            for (double v : periods) mean += v;
            mean /= std::max<size_t> (1, periods.size());
            for (double v : periods) var += (v - mean) * (v - mean);
            const double wobble = periods.empty() ? 0.0 : 1200.0 * std::log2 (1.0 + std::sqrt (var / periods.size()) / mean);
            double rms = 0.0;
            for (auto v : tail) rms += (double) v * v;
            std::printf ("  %5.1f Pa  %5.1f dB   %6.1f dB                                        %5.1f c\n", sigma,
                         10.0 * std::log10 (rms / tail.size() + 1e-12), 10.0 * std::log10 (between / std::max (tone, 1e-30) + 1e-12), wobble);
        }
        return 0;
    }

    if (mode == "onset")  // onset [preset] [fingering|note=E6] [p=<Pa>] [seed=<n>] [voicing options]: pitch and level every 10 ms as a note starts
    {
        const auto index = (size_t) (argc > 2 ? presetArg (argv[2]) : 0);
        auto g = presets()[index];
        windwayArgs (argc, argv, 3, g);
        auto voicing = presetVoicing (index);
        jetVoicingArgs (argc, argv, 3, voicing);
        voicing.vortexLoss *= vortexArg;
        int which = 0;
        double pressure = 500.0;
        for (int i = 3; i < argc; ++i)
        {
            const juce::String arg (argv[i]);
            if (arg.containsOnly ("0123456789")) which = arg.getIntValue();
            if (arg.startsWith ("p=")) pressure = arg.fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
        }
        auto fingerings = lowRegister (g);  // The index counts these; note=E6 picks any chart note instead
        for (int i = 3; i < argc; ++i)
            if (juce::String (argv[i]).startsWith ("note="))
                for (const auto& entry : chartFor (g.chart))
                    if (noteName (lowestNote (g) * std::pow (2.0, entry.semitones / 12.0)) == juce::String (argv[i]).fromFirstOccurrenceOf ("=", false, false).toStdString())
                    {
                        fingerings = { entry };
                        which = 0;
                        break;
                    }
        const auto& c = fingerings[(size_t) juce::jlimit (0, (int) fingerings.size() - 1, which)];
        const double target = targetHz (g, c, lowestNote (g));
        constexpr double rate = 48000.0;
        WhistleModel model;
        applyTestArgs (model);
        model.setGeometry (g);
        model.prepare (rate);
        model.setVoicing (voicing);
        auto controls = controlsFor (c.openness (g));
        std::vector<float> out ((size_t) (0.35 * rate), 0.0f);
        const int block = (int) (rate * 0.002);
        for (int start = 0; start < (int) out.size(); start += block)
        {
            controls.mouthPressure = (float) (pressure * std::min (1.0, start / (rate * 0.04)));
            model.setControls (controls);
            model.render (out.data() + start, std::min (block, (int) out.size() - start));
        }
        std::printf ("%s, %s at %.0f Pa (blown up over 40 ms), breath noise %.3f: per 10 ms, level (dBFS) and pitch (cents from %s)\n  ",
                     g.name.c_str(), c.name, pressure, voicing.breathNoise, c.name);
        const int window = (int) (0.01 * rate);
        for (int w = 0; w + window <= (int) out.size(); w += window)
        {
            double sum = 0.0, periodSum = 0.0, last = -1.0;
            int periods = 0;
            for (int i = w; i < w + window; ++i)
            {
                sum += (double) out[(size_t) i] * out[(size_t) i];
                if (i > 0 && out[(size_t) i - 1] < 0.0f && out[(size_t) i] >= 0.0f)
                {
                    const double t = i - 1 + out[(size_t) i - 1] / (out[(size_t) i - 1] - out[(size_t) i]);
                    if (last >= 0.0) { periodSum += t - last; ++periods; }
                    last = t;
                }
            }
            const double db = 10.0 * std::log10 (sum / window + 1e-12);
            if (periods > 0 && db > -60.0)
                std::printf ("%3d ms %5.0f dB %+5.0f c   ", w * 1000 / (int) rate, db, 1200.0 * std::log2 (rate * periods / periodSum / target));
            else
                std::printf ("%3d ms %5.0f dB    -     ", w * 1000 / (int) rate, db);
            if ((w / window) % 5 == 4)
                std::printf ("\n  ");
        }
        std::printf ("\n");
        return 0;
    }

    if (mode == "res")  // res [preset]: every scale fingering's resonances up to 8 kHz, and how far each is from a harmonic of the 2nd
    {
        const auto index = (size_t) (argc > 2 ? presetArg (argv[2]) : 0);
        auto g = presets()[index];
        windwayArgs (argc, argv, 3, g);
        std::printf ("%s: resonances (Hz), and in brackets cents from k x the second resonance (the second octave's harmonics)\n", g.name.c_str());
        for (const auto& c : lowRegister (g))
        {
            const auto r = resonances (g, c.openness (g), lowestNote (g) * 0.6, 8000.0);
            std::printf ("  %-6s", c.name);
            for (size_t k = 0; k < r.size() && k < 8; ++k)
            {
                std::printf (" %6.0f", r[k]);
                if (r.size() > 1 && k >= 1 && (k + 1) % 2 == 0)
                    std::printf (" (%+4.0f)", 1200.0 * std::log2 (r[k] / (r[1] * (double) ((k + 1) / 2))));
            }
            std::printf ("\n");
        }
        return 0;
    }

    if (mode == "stress")  // stress [preset] [seconds=30] [windowloss=0] [voicing options]: random fingering and breath; counts instability resets
    {
        const auto index = (size_t) (argc > 2 ? presetArg (argv[2]) : 0);
        auto g = presets()[index];
        windwayArgs (argc, argv, 3, g);
        auto voicing = presetVoicing (index);
        jetVoicingArgs (argc, argv, 3, voicing);
        voicing.vortexLoss *= vortexArg;
        double seconds = 30.0;
        for (int i = 3; i < argc; ++i)
            if (juce::String (argv[i]).startsWith ("seconds="))
                seconds = juce::String (argv[i]).fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
        constexpr double rate = 48000.0;
        WhistleModel model;
        applyTestArgs (model);
        model.setGeometry (g);
        model.prepare (rate);
        model.setVoicing (voicing);
        model.testWindowLoss = windowLossArg;
        std::mt19937 rng (3);
        std::uniform_real_distribution<double> uni (0.0, 1.0);
        Controls controls;
        double nextChange = 0.0, pressureTarget = 500.0, pressure = 0.0;
        std::vector<float> block ((size_t) (rate * 0.002));
        double peak = 0.0;
        int silentBlocksAfterSound = 0;
        for (double t = 0.0; t < seconds; t += 0.002)
        {
            if (t >= nextChange)
            {
                nextChange = t + 0.02 + 0.15 * uni (rng);
                for (int h = 0; h < kNumHoles; ++h)  // Mostly covered or open, sometimes partly (a finger on its way)
                {
                    const double r = uni (rng);
                    controls.openness[(size_t) h] = (float) (r < 0.45 ? 0.0 : r < 0.9 ? 1.0 : uni (rng));
                }
                pressureTarget = uni (rng) < 0.1 ? 0.0 : 100.0 * std::pow (60.0, uni (rng));  // 100 Pa .. 6 kPa
                for (int h = 0; h < kNumHoles; ++h)  // Fingers landing on the holes that have just closed
                    if (g.holes[(size_t) h].enabled && controls.openness[(size_t) h] < 0.05f)
                        model.fingerLands (h, (float) (2.0 * uni (rng)));
            }
            pressure += 0.2 * (pressureTarget - pressure);
            controls.mouthPressure = (float) pressure;
            std::fill (block.begin(), block.end(), 0.0f);
            model.setControls (controls);
            model.render (block.data(), (int) block.size());
            double rms = 0.0;
            for (auto v : block) { rms += (double) v * v; peak = std::max (peak, (double) std::abs (v)); }
            rms = std::sqrt (rms / (double) block.size());
            if (rms < 1.0e-7 && pressure > 300.0) ++silentBlocksAfterSound;
        }
        std::printf ("%s, %.0f s of random fingering (changes every 20-170 ms, some partly open holes) and breath (0-6 kPa):\n"
                     "  instability resets %d, peak output %.2f, 2 ms blocks silent while blowing > 300 Pa: %d\n",
                     g.name.c_str(), seconds, model.instabilityResets.load(), peak, silentBlocksAfterSound);
        return 0;
    }

    if (mode == "tap")  // tap [preset] [speed=<m/s>] [wav=<prefix>] [tap= knock= bodypitch= bodyring=]: a finger landing with no breath
    {
        const auto index = (size_t) (argc > 2 ? presetArg (argv[2]) : 0);
        auto g = presets()[index];
        auto voicing = presetVoicing (index);
        jetVoicingArgs (argc, argv, 3, voicing);
        float speed = 0.3f;
        for (int i = 3; i < argc; ++i)
            if (juce::String (argv[i]).startsWith ("speed="))
                speed = juce::String (argv[i]).fromFirstOccurrenceOf ("=", false, false).getFloatValue();
        constexpr double rate = 48000.0;
        std::printf ("%s, no breath: the lowest covered hole of each fingering tapped at %.2f m/s (tap %.1f, knock %.1f, body %.0f Hz, ring %.0f)\n"
                     "  note   fingering  peak dBFS  strongest Hz  bore resonance Hz  ms to -20 dB  ms to peak  sharpness\n",
                     g.name.c_str(), speed, voicing.fingerTap, voicing.bodyKnock, voicing.bodyPitch, voicing.bodyRing);
        std::vector<float> all;
        for (const auto& c : lowRegister (g))
        {
            const auto open = c.openness (g);
            int hole = -1;
            for (int h = 0; h < kNumHoles; ++h)
                if (g.holes[(size_t) h].enabled && open.holes[(size_t) h] < 0.5)
                    hole = h;
            if (hole < 0)
                continue;
            WhistleModel model;
            applyTestArgs (model);
            model.setGeometry (g);
            model.prepare (rate);
            model.setVoicing (voicing);
            auto controls = controlsFor (open);
            controls.mouthPressure = 0.0f;
            std::vector<float> out ((size_t) (0.35 * rate), 0.0f);
            model.setControls (controls);
            model.render (out.data(), 2400);          // Settle
            model.fingerLands (hole, speed);
            model.render (out.data() + 2400, (int) out.size() - 2400);
            all.insert (all.end(), out.begin(), out.end());
            float peak = 0.0f;
            size_t peakAt = 0;
            for (size_t i = 0; i < out.size(); ++i)
                if (std::abs (out[i]) > peak) { peak = std::abs (out[i]); peakAt = i; }
            size_t quiet = peakAt;
            for (size_t i = peakAt; i < out.size(); ++i)
                if (std::abs (out[i]) > 0.1f * peak)
                    quiet = i;
            double bestHz = 0.0, best = 0.0;
            for (double hz = 200.0; hz < 8000.0; hz *= 1.003)
            {
                double re = 0.0, im = 0.0;
                for (size_t i = 2400; i < out.size(); ++i)
                {
                    const double ph = 2.0 * juce::MathConstants<double>::pi * hz * (double) i / rate;
                    re += out[i] * std::cos (ph);
                    im += out[i] * std::sin (ph);
                }
                if (std::hypot (re, im) > best) { best = std::hypot (re, im); bestHz = hz; }
            }
            const auto res = resonances (g, open, lowestNote (g) * 0.6, lowestNote (g) * 6.0);
            // How sharp the attack is: the sample-to-sample change against the level over the first 15 ms.
            double change = 0.0, total = 0.0;
            for (size_t i = 2401; i < 2400 + (size_t) (0.015 * rate); ++i)
            {
                total += (double) out[i] * out[i];
                change += (double) (out[i] - out[i - 1]) * (out[i] - out[i - 1]);
            }
            std::printf ("  %-6s %s   %6.1f    %8.0f      %8.0f        %6.1f      %6.1f     %5.1f dB\n", c.name, c.holePattern (g).c_str(), 20.0 * std::log10 (peak + 1e-12), bestHz,
                         res.empty() ? 0.0 : res.front(), (double) (quiet - peakAt) * 1000.0 / rate, ((double) peakAt - 2400.0) * 1000.0 / rate,
                         10.0 * std::log10 (change / (total + 1e-20) + 1e-12));
        }
        saveWavArg (argc, argv, "taps", all, rate);
        return 0;
    }

    if (mode == "release")  // release [preset] [note=G5] [pa=<Pa>] [to=<share>] [ms=<ramp>] [voicing options]: a note as the breath falls
    {
        // A real whistle's sound follows the breath down at once (the Golden with WARBL measuring mouth pressure:
        // ~-11 dB when the breath has fallen to half). Holds a note, lowers the breath to a share of it over a
        // ramp, and logs every 2 ms the level against the note's, the jet's swing across the edge and what it
        // feeds the bore (drive and vortex loss, H1-band rms), then the level the lower breath settles at.
        const auto index = (size_t) (argc > 2 ? presetArg (argv[2]) : 0);
        auto g = presets()[index];
        windwayArgs (argc, argv, 3, g);
        auto voicing = presetVoicing (index);
        voicing.breathNoise = 0.0f;
        jetVoicingArgs (argc, argv, 3, voicing);
        voicing.vortexLoss *= vortexArg;
        double pressure = 400.0, share = 0.4, rampMs = 15.0;
        std::string noteArg = "G5";
        for (int i = 3; i < argc; ++i)
        {
            const juce::String arg (argv[i]);
            const double value = arg.fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
            if (arg.startsWith ("pa=")) pressure = value;
            if (arg.startsWith ("to=")) share = value;
            if (arg.startsWith ("ms=")) rampMs = value;
            if (arg.startsWith ("note=")) noteArg = arg.fromFirstOccurrenceOf ("=", false, false).toStdString();
        }
        const ChartFingering* chosen = nullptr;
        for (const auto& entry : chartFor (g.chart))
            if (noteName (lowestNote (g) * std::pow (2.0, entry.semitones / 12.0)) == noteArg)
            {
                chosen = &entry;
                break;
            }
        if (chosen == nullptr) { std::printf ("No chart note %s\n", noteArg.c_str()); return 1; }
        constexpr double rate = 48000.0;
        auto controls = controlsFor (chosen->openness (g));
        WhistleModel model;
        model.setGeometry (g);
        model.prepare (rate);
        model.setVoicing (voicing);
        std::vector<float> jetLog;
        std::vector<float> out;
        auto renderMs = [&] (double pa, double ms)
        {
            controls.mouthPressure = (float) pa;
            model.setControls (controls, 0.001);
            const auto n = (size_t) (ms * rate / 1000.0);
            out.resize (out.size() + n);
            model.render (out.data() + out.size() - n, (int) n);
        };
        for (int k = 0; k < 600; ++k)  // 0.6 s to settle
            renderMs (pressure, 1.0);
        auto rms = [] (const float* x, size_t n) { double s = 0.0; for (size_t i = 0; i < n; ++i) s += (double) x[i] * x[i]; return std::sqrt (s / (double) std::max<size_t> (1, n)); };
        const double noteLevel = rms (out.data() + out.size() - (size_t) (0.1 * rate), (size_t) (0.1 * rate));
        std::printf ("%s, %s %s at %.0f Pa, breath to %.0f %% over %.0f ms\n"
                     "     ms     Pa  jet m/s  level dB   swing max  drive  vortex (Pa rms over 2 ms)\n",
                     g.name.c_str(), noteArg.c_str(), chosen->holePattern (g).c_str(), pressure, share * 100.0, rampMs);
        model.jetLog = &jetLog;
        const size_t perStep = (size_t) (0.002 * rate);
        for (int step = -5; step < 60; ++step)
        {
            const double t = step * 2.0;
            const double pa = t <= 0.0 ? pressure : t >= rampMs ? pressure * share : pressure * (1.0 - (1.0 - share) * t / rampMs);
            jetLog.clear();
            renderMs (pa, 1.0);
            renderMs (pa, 1.0);
            double swing = 0.0, drive = 0.0, vortex = 0.0;
            const size_t samples = jetLog.size() / 4;
            for (size_t i = 0; i < samples; ++i)
            {
                swing = std::max (swing, (double) std::abs (jetLog[4 * i]));
                drive += (double) jetLog[4 * i + 2] * jetLog[4 * i + 2];
                vortex += (double) jetLog[4 * i + 3] * jetLog[4 * i + 3];
            }
            const double level = rms (out.data() + out.size() - perStep, perStep);
            std::printf ("  %+5.0f %6.0f  %6.1f   %7.1f     %6.2f  %6.1f  %6.1f\n", t, pa, (double) model.jetVelocity.load(),
                         20.0 * std::log10 (level / noteLevel + 1e-12), swing, std::sqrt (drive / std::max<size_t> (1, samples)),
                         std::sqrt (vortex / std::max<size_t> (1, samples)));
        }
        model.jetLog = nullptr;
        for (int k = 0; k < 600; ++k)
            renderMs (pressure * share, 1.0);
        const double settled = rms (out.data() + out.size() - (size_t) (0.1 * rate), (size_t) (0.1 * rate));
        std::printf ("  settles at %.1f dB after 0.6 s at %.0f Pa\n", 20.0 * std::log10 (settled / noteLevel + 1e-12), pressure * share);
        saveWavArg (argc, argv, "release", out, rate);
        return 0;
    }

    if (mode == "inside")  // inside [preset] [fingering index] [high] [edge= vortex= st=]: the jet and the window flow while a note plays
    {
        const auto index = (size_t) (argc > 2 ? presetArg (argv[2]) : 0);
        auto g = presets()[index];
        windwayArgs (argc, argv, 3, g);
        auto voicing = presetVoicing (index);
        voicing.breathNoise = 0.0f;
        int which = 0;
        bool highHarmonics = false;
        for (int i = 3; i < argc; ++i)
        {
            const juce::String arg (argv[i]);
            if (arg.containsOnly ("0123456789")) which = arg.getIntValue();
            if (arg == "high") highHarmonics = true;
        }
        voicing.breathNoise = 0.0f;  // Off unless noise= is given
        jetVoicingArgs (argc, argv, 3, voicing);
        voicing.vortexLoss *= vortexArg;
        auto fingerings = lowRegister (g);
        for (int i = 3; i < argc; ++i)  // note=E6: any chart note (its fingering), instead of a low-register index
            if (juce::String (argv[i]).startsWith ("note="))
                for (const auto& entry : chartFor (g.chart))
                    if (noteName (lowestNote (g) * std::pow (2.0, entry.semitones / 12.0)) == juce::String (argv[i]).fromFirstOccurrenceOf ("=", false, false).toStdString())
                    {
                        fingerings = { entry };
                        which = 0;
                        break;
                    }
        const auto& c = fingerings[(size_t) juce::jlimit (0, (int) fingerings.size() - 1, which)];
        std::printf ("%s, %s, edge offset %.2f mm, vortex loss %.2f, Strouhal %.3f, jet gain %.2f, slow-jet growth %.2f, %d stage(s)\n"
                     "  swing: deflection minus edge over the jet half-width (min/max); sat: share of time |x| > half-width\n"
                     "  harmonics in dB re H1 of: window flow (into the bore), jet flow, sound out\n\n"
                     "  Pa     f0 Hz  dBFS   swing min/max  sat    flow H2 H3 H4      jet H2 H3 H4      out H2 H3 H4   drive/vortex H1 Pa\n",
                     g.name.c_str(), c.holePattern (g).c_str(), g.edgeOffset * 1000.0, voicing.vortexLoss, voicing.jetStrouhal, voicing.jetGain,
                     voicing.slowJetGrowth, voicing.jetStages);
        constexpr double rate = 48000.0;
        std::vector<double> pressures { 150.0, 250.0, 350.0, 500.0, 600.0, 700.0, 800.0, 900.0, 1050.0, 1200.0, 1500.0 };
        for (int i = 3; i < argc; ++i)  // pa=60,100,150: other pressures (Pa)
            if (juce::String (argv[i]).startsWith ("pa="))
            {
                pressures.clear();
                for (const auto& t : juce::StringArray::fromTokens (juce::String (argv[i]).fromFirstOccurrenceOf ("=", false, false), ",", ""))
                    pressures.push_back (t.getDoubleValue());
            }
        for (double pressure : pressures)
        {
            WhistleModel model;
            applyTestArgs (model);
            model.setGeometry (g);
            model.prepare (rate);
            model.setVoicing (voicing);
            model.testWindowLoss = windowLossArg;
            std::vector<float> flowLog, jetLog;
            auto controls = controlsFor (c.openness (g));
            for (int i = 3; i < argc; ++i)  // thumb=0.4: the thumb hole's openness, for a pinched note
                if (juce::String (argv[i]).startsWith ("thumb="))
                    controls.openness[0] = juce::String (argv[i]).fromFirstOccurrenceOf ("=", false, false).getFloatValue();
            std::vector<float> out ((size_t) (0.6 * rate), 0.0f);
            const int block = (int) (rate * 0.002);
            for (int start = 0; start < (int) out.size(); start += block)
            {
                if (start >= (int) (0.4 * rate)) { model.windowFlowLog = &flowLog; model.jetLog = &jetLog; }
                controls.mouthPressure = (float) (pressure * std::min (1.0, start / (rate * 0.04)));
                model.setControls (controls);
                model.render (out.data() + start, std::min (block, (int) out.size() - start));
            }
            model.windowFlowLog = nullptr;
            model.jetLog = nullptr;
            double clarity = 0.0;
            const double f0 = measurePitch (out, rate, clarity);
            if (f0 <= 0.0 || clarity < 0.8)
            {
                std::printf ("  %4.0f   (no clear note)\n", pressure);
                continue;
            }
            const double inner = rate * (double) flowLog.size() / (0.2 * rate);
            auto harmonic = [&] (const std::vector<float>& x, size_t stride, size_t offset, double r, int k)
            {
                const size_t n = x.size() / stride;
                double re = 0.0, im = 0.0;
                for (size_t i = 0; i < n; ++i)
                {
                    const double ph = 2.0 * juce::MathConstants<double>::pi * k * f0 * (double) i / r;
                    re += x[i * stride + offset] * std::cos (ph);
                    im += x[i * stride + offset] * std::sin (ph);
                }
                return 2.0 * std::hypot (re, im) / (double) n;
            };
            const std::vector<float> tail (out.end() - (long) (0.2 * rate), out.end());
            const float hw = 1.0f;  // The log holds the deflection already in the jet's half-widths
            float lo = 1.0e9f, hi = -1.0e9f;
            size_t saturated = 0;
            for (size_t i = 0; i < jetLog.size(); i += 4)
            {
                lo = std::min (lo, jetLog[i] / hw);
                hi = std::max (hi, jetLog[i] / hw);
                saturated += std::abs (jetLog[i]) > hw ? 1 : 0;
            }
            double rms = 0.0;
            for (auto v : tail) rms += (double) v * v;
            auto rel = [&] (const std::vector<float>& x, size_t stride, size_t offset, double r)
            {
                const double h1 = harmonic (x, stride, offset, r, 1);
                std::printf ("   ");
                for (int k = 2; k <= 4; ++k)
                    std::printf (" %3.0f", 20.0 * std::log10 (harmonic (x, stride, offset, r, k) / h1 + 1.0e-9));
                std::printf ("    ");
            };
            std::printf ("  %4.0f  %7.1f %5.1f   %5.2f/%5.2f  %3.0f%%", pressure, f0, 10.0 * std::log10 (rms / (double) tail.size() + 1.0e-12), lo, hi,
                         100.0 * (double) saturated / (double) (jetLog.size() / 4));
            rel (flowLog, 1, 0, inner);
            rel (jetLog, 4, 1, inner);
            rel (tail, 1, 0, rate);
            std::printf ("%6.0f /%5.0f", harmonic (jetLog, 4, 2, inner, 1), harmonic (jetLog, 4, 3, inner, 1));
            if (highHarmonics)  // high: the sound's H5-H10 too
            {
                const double h1 = harmonic (tail, 1, 0, rate, 1);
                std::printf ("   ");
                for (int k = 5; k <= 10; ++k)
                    std::printf (" %3.0f", 20.0 * std::log10 (harmonic (tail, 1, 0, rate, k) / h1 + 1.0e-9));
                // and H6-H10 of the jet flow and of the window flow, each re its own H1
                for (const auto& [x, stride, offset] : { std::tuple { &jetLog, (size_t) 4, (size_t) 0 }, std::tuple { &jetLog, (size_t) 4, (size_t) 1 }, std::tuple { &flowLog, (size_t) 1, (size_t) 0 } })
                {
                    const double r1 = harmonic (*x, stride, offset, inner, 1);
                    std::printf ("   ");
                    for (int k = 6; k <= 10; ++k)
                        std::printf (" %3.0f", 20.0 * std::log10 (harmonic (*x, stride, offset, inner, k) / r1 + 1.0e-9));
                }
            }
            std::printf ("\n");
        }
        return 0;
    }

    if (mode == "rough")  // rough [preset] [voicing options]: second- and third-octave notes held steady, inharmonic tones and flutter
    {
        // A second oscillation at another resonance of the bore, alongside the note (not locked to its harmonics),
        // mixes with the note's harmonics into tones a few tens of Hz from them: a rattling, metallic "trrrr".
        const auto index = (size_t) (argc > 2 ? presetArg (argv[2]) : 0);
        auto g = presets()[index];
        windwayArgs (argc, argv, 3, g);
        auto voicing = presetVoicing (index);
        voicing.breathNoise = 0.0f;  // Only the oscillation itself, unless noise= is given
        jetVoicingArgs (argc, argv, 3, voicing);
        float edgeNoiseScale = 1.0f, wobbleScale = 1.0f;  // edgenoise=, wobble=: the noise's two paths
        for (int i = 3; i < argc; ++i)
        {
            const juce::String arg (argv[i]);
            if (arg.startsWith ("edgenoise=")) edgeNoiseScale = arg.fromFirstOccurrenceOf ("=", false, false).getFloatValue();
            if (arg.startsWith ("wobble=")) wobbleScale = arg.fromFirstOccurrenceOf ("=", false, false).getFloatValue();
        }
        voicing.vortexLoss *= vortexArg;
        constexpr double rate = 48000.0;
        std::printf ("%s, breath noise off. Per note and pressure: the strongest component that is not a harmonic (more than 40 Hz from one,\n"
                     "dB re the fundamental, 200 Hz-9 kHz) and the level's flutter at 15-80 Hz (%% of the level). '<' marks > -45 dB or > 1 %%.\n\n",
                     g.name.c_str());
        int rough = 0, total = 0;
        for (const auto& c : chartFor (g.chart))
        {
            if (c.reg < 2)
                continue;
            std::printf ("  %-6s %s ", c.name, c.holePattern (g).c_str());
            for (double pressure : { 1200.0, 1600.0, 2000.0, 2500.0, 3000.0, 3600.0 })
            {
                WhistleModel model;
                applyTestArgs (model);
                model.setGeometry (g);
                model.prepare (rate);
                model.setVoicing (voicing);
                model.testEdgeNoise = edgeNoiseScale;
                model.testJetWobble = wobbleScale;
                auto controls = controlsFor (c.openness (g));
                std::vector<float> out ((size_t) (3.0 * rate), 0.0f);
                const int block = (int) (rate * 0.002);
                for (int start = 0; start < (int) out.size(); start += block)
                {
                    controls.mouthPressure = (float) (pressure * std::min (1.0, start / (rate * 0.04)));
                    model.setControls (controls);
                    model.render (out.data() + start, std::min (block, (int) out.size() - start));
                }
                const std::vector<float> tail (out.end() - (long) (0.8 * rate), out.end());
                saveWavArg (argc, argv, juce::String (c.name).replace (" ", "-") + "-" + juce::String ((int) pressure), out, rate);
                double clarity = 0.0;
                const double f0 = measurePitch (tail, rate, clarity);
                if (f0 <= 0.0)
                {
                    std::printf ("  %4.0f: -        ", pressure);
                    continue;
                }
                constexpr int order = 16;
                const size_t n = (size_t) 1 << order;
                std::vector<float> buffer (2 * n, 0.0f);
                for (size_t k = 0; k < tail.size(); ++k)
                    buffer[k] = tail[k] * (float) (0.5 - 0.5 * std::cos (2.0 * juce::MathConstants<double>::pi * (double) k / (double) tail.size()));
                juce::dsp::FFT (order).performFrequencyOnlyForwardTransform (buffer.data());
                const double binHz = rate / (double) n;
                double top = 1e-12, other = 1e-12, otherHz = 0.0;
                for (size_t b = (size_t) (200.0 / binHz); b < (size_t) (9000.0 / binHz); ++b)
                {
                    const double hz = (double) b * binHz, m = buffer[b];
                    const double fromHarmonic = std::abs (hz - f0 * std::round (hz / f0));
                    if (fromHarmonic < 15.0)
                        top = std::max (top, m);
                    else if (fromHarmonic > 40.0 && m > other)
                    {
                        other = m;
                        otherHz = hz;
                    }
                }
                const double inharmonic = 20.0 * std::log10 (other / top);
                // Flutter: the level in 5 ms steps, its strongest swing at 15-80 Hz.
                const size_t step = (size_t) (0.005 * rate);
                std::vector<double> level;
                for (size_t k = 0; k + step <= tail.size(); k += step)
                {
                    double e = 0.0;
                    for (size_t j = k; j < k + step; ++j)
                        e += (double) tail[j] * tail[j];
                    level.push_back (std::sqrt (e / (double) step));
                }
                double mean = 0.0;
                for (double v : level) mean += v;
                mean /= (double) level.size();
                double flutter = 0.0;
                for (double hz = 15.0; hz <= 80.0; hz += 1.0)
                {
                    double re = 0.0, im = 0.0;
                    for (size_t k = 0; k < level.size(); ++k)
                    {
                        const double ph = 2.0 * juce::MathConstants<double>::pi * hz * (double) k * 0.005;
                        re += (level[k] - mean) * std::cos (ph);
                        im += (level[k] - mean) * std::sin (ph);
                    }
                    flutter = std::max (flutter, 2.0 * std::hypot (re, im) / (double) level.size() / mean);
                }
                const bool bad = inharmonic > -45.0 || flutter > 0.01;
                rough += bad ? 1 : 0;
                ++total;
                std::printf ("  %4.0f:%5.0f@%4.0f %4.1f%%%s", pressure, inharmonic, otherHz, 100.0 * flutter, bad ? "<" : " ");
            }
            std::printf ("\n");
        }
        std::printf ("\n%d of %d rough\n", rough, total);
        return 0;
    }

    if (mode == "radiation")  // radiation [preset] [p=<Pa>]: harmonics from the window and from the holes and foot
    {
        const auto index = (size_t) (argc > 2 ? presetArg (argv[2]) : 0);
        auto g = presets()[index];
        windwayArgs (argc, argv, 3, g);
        auto voicing = presetVoicing (index);
        voicing.breathNoise = 0.0f;
        jetVoicingArgs (argc, argv, 3, voicing);
        bool high = false;  // high: H1 and H6-H10, window against body
        for (int i = 3; i < argc; ++i)
            if (juce::String (argv[i]) == "high") high = true;
        double pressure = 700.0;
        for (int i = 3; i < argc; ++i)
            if (juce::String (argv[i]).startsWith ("p="))
                pressure = juce::String (argv[i]).fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
        std::printf ("%s at %.0f Pa: harmonic levels (dBFS) at the listener 0.5 m in front of the window, from everything,\n"
                     "from the window alone, and from the holes and foot alone; 'power' adds the two parts' powers (as a room\n"
                     "would, roughly) instead of their pressures.\n\n  fingering        H1: all  window  body  power    H2: all  window  body  power    H3: all  power\n",
                     g.name.c_str(), pressure);
        constexpr double rate = 48000.0;
        for (const auto& c : lowRegister (g))
        {
            auto render = [&] (float window, float body)
            {
                WhistleModel model;
                applyTestArgs (model);
                model.setGeometry (g);
                model.prepare (rate);
                model.setVoicing (voicing);
                model.testWindowRadiation = window;
                model.testBodyRadiation = body;
                model.vortexLoss = voicing.vortexLoss * vortexArg;  // vortex= scales the preset's
                auto controls = controlsFor (c.openness (g));
                std::vector<float> out ((size_t) (0.6 * rate), 0.0f);
                const int block = (int) (rate * 0.002);
                for (int start = 0; start < (int) out.size(); start += block)
                {
                    controls.mouthPressure = (float) (pressure * std::min (1.0, start / (rate * 0.04)));
                    model.setControls (controls);
                    model.render (out.data() + start, std::min (block, (int) out.size() - start));
                }
                return out;
            };
            const auto all = render (1.0f, 1.0f), window = render (1.0f, 0.0f), body = render (0.0f, 1.0f);
            double clarity = 0.0;
            const double f0 = measurePitch (all, rate, clarity);
            if (f0 <= 0.0)
            {
                std::printf ("  %s   (no clear note)\n", c.holePattern (g).c_str());
                continue;
            }
            auto harmonic = [&] (const std::vector<float>& x, int k)  // Amplitude at k f0 over the last 0.2 s
            {
                const size_t n = (size_t) (0.2 * rate), from = x.size() - n;
                double re = 0.0, im = 0.0;
                for (size_t i = 0; i < n; ++i)
                {
                    const double ph = 2.0 * juce::MathConstants<double>::pi * k * f0 * (double) i / rate;
                    re += x[from + i] * std::cos (ph);
                    im += x[from + i] * std::sin (ph);
                }
                return 2.0 * std::hypot (re, im) / (double) n;
            };
            auto db = [] (double a) { return 20.0 * std::log10 (a + 1.0e-9); };
            std::printf ("  %s  ", c.holePattern (g).c_str());
            if (high)
            {
                const double h1 = harmonic (all, 1);
                std::printf ("H1 %5.1f dB; H6-H10 re H1, window/body:", db (h1));
                for (int k = 6; k <= 10; ++k)
                    std::printf ("  %4.0f/%4.0f", db (harmonic (window, k) / h1), db (harmonic (body, k) / h1));
                std::printf ("\n");
                continue;
            }
            for (int k = 1; k <= 3; ++k)
            {
                const double a = harmonic (all, k), w = harmonic (window, k), b = harmonic (body, k);
                if (k < 3)
                    std::printf ("      %6.1f %6.1f %6.1f %6.1f", db (a), db (w), db (b), db (std::hypot (w, b)));
                else
                    std::printf ("      %6.1f %6.1f", db (a), db (std::hypot (w, b)));
            }
            std::printf ("\n");
        }
        return 0;
    }

    if (mode == "jet")  // jet [preset]: jet stability from the windway profile, against the model's current jet
    {
        const auto index = (size_t) (argc > 2 ? presetArg (argv[2]) : 0);
        const auto& g = presets()[index];
        const auto v = presetVoicing (index);
        const double h = g.windwayHeight, w = g.windowLength;
        constexpr double nu = kAirViscosity / kAirDensity;

        std::printf ("Check: thin shear layers (theta/h 0.003) against Rayleigh's vortex-sheet jet. alpha h:\n");
        for (double om : { 0.05, 0.1, 0.2, 0.4, 0.8 })
        {
            const auto vs = vortexSheetJetWavenumber (om), ry = jetWavenumber (om, 0.003);
            std::printf ("  omega h/U %.2f: vortex sheet %.4f%+.4fi   Rayleigh %.4f%+.4fi\n", om, vs.real(), vs.imag(), ry.real(), ry.imag());
        }

        {
            const double u = std::sqrt (2.0 * 1000.0 / kAirDensity);
            const double theta = std::min (0.067 * h, 0.664 * std::sqrt (nu * g.windwayLength / u));
            std::printf ("\nFull jet response (receptivity v/(i omega) and growth) at 1000 Pa (theta/h %.3f), in units of v h/U.\n"
                         "It keeps rising up to the jet's cutoff (omega h/U ~1.3, Strouhal f h/U ~0.2); the model's band-pass is centred\n"
                         "at Strouhal %.3f. With the theory's band (WhistleCheck chart st=0.16 conv=0.49) most notes stop speaking:\n"
                         "the jet favours high resonances, as Adachi and Qian (2025) found with a measured jet response.\n"
                         "  omega h/U   theory\n", theta / h, v.jetStrouhal);
            for (double om : { 0.03, 0.06, 0.1, 0.15, 0.25, 0.4, 0.6, 0.9, 1.2 })
            {
                const auto r = jetResponse (om, w / h, theta / h);
                std::printf ("    %5.2f    %+6.1f dB %+5.0f deg\n", om, 20.0 * std::log10 (std::abs (r)), std::arg (r) * 180.0 / juce::MathConstants<double>::pi);
            }
        }

        std::printf ("\n%s: windway %.1f mm long, %.2f mm high; window %.1f mm (W/h %.1f).\n"
                     "Per frequency: phase speed c/U and growth over the window (dB) from the profile theory, then\n"
                     "the model's current jet (delay at %.2f U, band-pass at Strouhal %.3f, growth e^(0.38 W/h)).\n",
                     g.name.c_str(), g.windwayLength * 1000.0, h * 1000.0, w * 1000.0, w / h, v.jetConvection, v.jetStrouhal);
        for (double pressure : { 300.0, 1000.0, 3000.0 })
        {
            const double u = std::sqrt (2.0 * pressure / kAirDensity);
            const double theta = std::min (0.067 * h, 0.664 * std::sqrt (nu * g.windwayLength / u));  // Blasius, at most Poiseuille
            std::printf ("\n  %.0f Pa: U %.0f m/s, boundary layers theta/h %.3f\n     f (Hz)  omega h/U    theory c/U  growth     model c/U  gain\n",
                         pressure, u, theta / h);
            Complex guess (0.0, 0.0);
            for (double f : { 300.0, 600.0, 1200.0, 2400.0, 4800.0 })
            {
                const double om = 2.0 * juce::MathConstants<double>::pi * f * h / u;
                const auto k = jetWavenumber (om, theta / h, guess);
                // The model: band-pass(es) (unity at the centre) and a pure delay, times the fixed growth.
                const double centre = 2.0 * juce::MathConstants<double>::pi * v.jetStrouhal;  // omega h/U at the centre
                const std::complex<double> s (0.0, om / centre);
                const auto bp = std::pow (s / (1.0 / 0.7) / (s * s + s / 0.7 + 1.0) * (1.0 / 0.7) * 0.7, 2.0);  // two stages, Q 0.7
                const double modelGain = 20.0 * std::log10 (std::abs (bp) * std::exp (0.38 * w / h));
                const double phaseDelay = om * w / h / v.jetConvection - std::arg (bp);  // radians
                const double modelSpeed = om * w / h / phaseDelay;
                if (std::isfinite (k.real()))
                {
                    guess = k;
                    std::printf ("    %6.0f   %6.3f      %6.2f   %+6.1f dB    %6.2f   %+6.1f dB\n", f, om, om / k.real(),
                                 -k.imag() * w / h * 20.0 / std::log (10.0), modelSpeed, modelGain);
                }
                else
                    std::printf ("    %6.0f   %6.3f      (no growing wave)      %6.2f   %+6.1f dB\n", f, om, modelSpeed, modelGain);
            }
        }
        {
            // The theory as taps (the time-domain jet, voicing jetModel 1): taps, and the response they give back.
            const double u = std::sqrt (2.0 * 600.0 / kAirDensity);
            const double theta = std::min (0.067 * h, 0.664 * std::sqrt (nu * g.windwayLength / u));
            double neutral = 0.0;
            const double step = 1.0;
            double cutoff = 0.3;
            for (int i = 3; i < argc; ++i)
                if (juce::String (argv[i]).startsWith ("cutoff=")) cutoff = juce::String (argv[i]).fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
        {
            // Voicing::jetDispersion's fit (the preset's convection and band centre), at the lowest note's speed.
            const double referenceSpeed = std::max (5.0, presetLowestNote (g) * g.windwayHeight / 0.02);
            const double thetaH = std::min (0.067, 0.664 * std::sqrt (1.5e-5 * g.windwayLength / referenceSpeed) / g.windwayHeight);
            const auto presetJet = presetVoicing (index);
            for (double share : { 0.5, 1.0 })
            {
                // The taps' own phase speed: c / U = Omega (W / h) / phase, the phase unwrapped from low Omega up.
                constexpr double step = 0.5;
                const double windowH = g.windowLength / g.windwayHeight;
                const auto taps = jetDispersionTaps (windowH, thetaH, presetJet.jetConvection, presetJet.jetStrouhal, share, step, 64);
                std::printf ("Dispersion %.1f (convection %.2f at the band centre, Strouhal %.3f), as 64 taps %.1f h/U apart:\n   c/U  ",
                             share, presetJet.jetConvection, presetJet.jetStrouhal, step);
                double unwrapped = 0.0, last = 0.0;
                for (int i = 1; i <= 400; ++i)
                {
                    const double omegaH = 0.001 * i;
                    std::complex<double> response { 0.0, 0.0 };
                    double gain = 0.0;
                    for (size_t k = 0; k < taps.size(); ++k)
                        response += taps[k] * std::exp (std::complex<double> (0.0, -omegaH * step * (double) k));
                    double phase = -std::arg (response);
                    while (phase - last > 3.14159) phase -= 2.0 * 3.14159265358979;
                    while (phase - last < -3.14159) phase += 2.0 * 3.14159265358979;
                    last = phase;
                    unwrapped = phase;
                    gain = std::abs (response);
                    if (i == 40 || i == 60 || i == 80 || i == 120 || i == 170 || i == 250 || i == 350)
                        std::printf ("  %.2f: %.2f (%+.1f dB)", omegaH, omegaH * windowH / unwrapped, 20.0 * std::log10 (gain));
                }
                std::printf ("\n");
            }
        }
            const auto taps = jetImpulseResponse (w / h, theta / h, step, 64, cutoff, &neutral);
            std::printf ("\nAs taps (600 Pa, theta/h %.3f, step %.1f h/U, neutral omega h/U %.2f):\n ", theta / h, step, neutral);
            for (size_t k = 0; k < taps.size(); ++k)
                std::printf ("%s%6.2f", k % 16 == 0 ? "\n   " : " ", taps[k]);
            std::printf ("\n  omega h/U    theory            taps\n");
            for (double om : { 0.03, 0.06, 0.1, 0.15, 0.25, 0.4, 0.6, 0.9 })
            {
                std::complex<double> sum = 0.0;
                for (size_t k = 0; k < taps.size(); ++k)
                    sum += taps[k] * std::exp (std::complex<double> (0.0, -om * (double) k * step));
                const auto r = jetResponse (om, w / h, theta / h);
                std::printf ("    %5.2f   %+6.1f dB %+5.0f deg   %+6.1f dB %+5.0f deg\n", om, 20.0 * std::log10 (std::abs (r)),
                             std::arg (r) * 180.0 / juce::MathConstants<double>::pi, 20.0 * std::log10 (std::abs (sum)),
                             std::arg (sum) * 180.0 / juce::MathConstants<double>::pi);
            }
        }
        return 0;
    }

    if (mode == "breath")  // breath [preset] [wav=<prefix>]: register thresholds in slow and fast pressure sweeps, up and back down
    {
        const auto index = (size_t) (argc > 2 ? presetArg (argv[2]) : 0);
        auto g = presets()[index];
        instrumentGeometryArg (argc, argv, 3, g);
        windwayArgs (argc, argv, 3, g);
        auto voicing = presetVoicing (index);
        instrumentVoicingArg (argc, argv, 3, voicing);
        windwayNoiseArg (argc, argv, voicing);
        voicing.windwayMass = windwayMass;
        voicing.windwayFriction = windwayFriction;
        jetVoicingArgs (argc, argv, 3, voicing);
        voicing.vortexLoss *= vortexArg;
        std::printf ("%s: breath swept from 100 to 5000 Pa and back (exponentially), slowly (4 s each way) and fast (1 s).\n"
                     "Which register sounds over which pressures, in the order heard (1 = low register, - = no clear note,\n"
                     "below -40 dBFS or not on a resonance). Going up and coming down differ: flutes have hysteresis. A brief 1\n"
                     "between registers 2 and 3 is the crossover: both sound at once, and together they repeat at the low note.\n",
                     g.name.c_str());

        constexpr double rate = 48000.0, lo = 100.0, hi = 5000.0;
        for (const auto& c : lowRegister (g))
        {
            const auto open = c.openness (g);
            const auto res = resonances (g, open, lowestNote (g) * 0.6, 8000.0);
            std::printf ("\n  %-6s %s  resonances", c.name, c.holePattern (g).c_str());
            for (size_t r = 0; r < std::min<size_t> (3, res.size()); ++r)
                std::printf (" %.0f", res[r]);
            std::printf (" Hz\n");

            for (double sweep : { 4.0, 1.0 })
            {
                // Up, hold the top for 0.2 s, back down, then a short silence.
                auto pressureAt = [sweep] (double t)
                {
                    if (t < sweep) return lo * std::pow (hi / lo, t / sweep);
                    if (t < sweep + 0.2) return hi;
                    if (t < 2.0 * sweep + 0.2) return hi * std::pow (lo / hi, (t - sweep - 0.2) / sweep);
                    return 0.0;
                };
                const double seconds = 2.0 * sweep + 0.4;
                const auto out = playGesture (g, voicing, open, pressureAt, seconds, rate);
                if (sweep > 2.0)
                    saveWavArg (argc, argv, c.name, out, rate);

                // Analyse 100 ms windows every 10 ms; each is labelled with the pressure at its centre.
                struct Segment { int reg; double from, to; int windows; };
                std::vector<Segment> segments;
                const auto window = (size_t) (0.1 * rate);
                for (double t = 0.12; t < 2.0 * sweep + 0.2; t += 0.01)
                {
                    const auto end = (size_t) (t * rate);
                    int reg = 0;
                    if (levelDb (out, end - window / 2, end) > -40.0)
                    {
                        const std::vector<float> chunk (out.begin() + (long) (end - window - (size_t) (rate / 120.0) - 4), out.begin() + (long) end);
                        double clarity = 0.0;
                        const double f = measurePitch (chunk, rate, clarity);
                        for (size_t r = 0; f > 0.0 && clarity > 0.8 && r < res.size(); ++r)
                            if (std::abs (1200.0 * std::log2 (f / res[r])) < 80.0)
                                reg = (int) r + 1;
                    }
                    const double p = pressureAt (t - 0.05);
                    if (segments.empty() || segments.back().reg != reg)
                        segments.push_back ({ reg, p, p, 1 });
                    else
                    {
                        segments.back().to = p;
                        ++segments.back().windows;
                    }
                }
                // Drop blips shorter than 30 ms, then merge neighbours that became equal.
                std::vector<Segment> clean;
                for (const auto& sgm : segments)
                {
                    if (sgm.windows < 3 && ! clean.empty())
                    {
                        clean.back().to = sgm.to;
                        continue;
                    }
                    if (! clean.empty() && clean.back().reg == sgm.reg)
                        clean.back().to = sgm.to;
                    else
                        clean.push_back (sgm);
                }
                std::printf ("    %s:", sweep > 2.0 ? "slow" : "fast");
                for (const auto& sgm : clean)
                    std::printf ("  %s %.0f-%.0f", sgm.reg == 0 ? "-" : std::to_string (sgm.reg).c_str(), sgm.from, sgm.to);
                std::printf ("\n");
            }
        }
        return 0;
    }

    if (mode == "ranges")  // ranges [preset] [notes=D5,-oxxxxx-,...] [rate=<%/s>] [trace] [voicing options]: each note's start, break and pitch span at a player's swell
    {
        // A player's swell, not breath's fast sweep: the pressure rises 15 % a second (the real swells:
        // Real-examples/Golden-pressure-1-swells-*, D5 150 -> 300 Pa in ~5 s), as rising ramps faster than a few
        // hundred Pa/s hold the low register longer (Terrien et al. 2015). Then back down at the same rate.
        const auto index = (size_t) (argc > 2 ? presetArg (argv[2]) : 0);
        auto g = presets()[index];
        windwayArgs (argc, argv, 3, g);
        auto voicing = presetVoicing (index);
        voicing.windwayMass = windwayMass;
        voicing.windwayFriction = windwayFriction;
        jetVoicingArgs (argc, argv, 3, voicing);
        voicing.vortexLoss *= vortexArg;
        double perSecond = 0.15;
        juce::StringArray wanted;
        for (int k = 3; k < argc; ++k)
        {
            const juce::String arg (argv[k]);
            if (arg.startsWith ("rate=")) perSecond = arg.fromFirstOccurrenceOf ("=", false, false).getDoubleValue() / 100.0;
            if (arg.startsWith ("notes=")) wanted = juce::StringArray::fromTokens (arg.fromFirstOccurrenceOf ("=", false, false), ",", "");
        }
        constexpr double rate = 48000.0, lo = 80.0, hi = 4000.0;
        const double sweep = std::log (hi / lo) / std::log (1.0 + perSecond);
        std::printf ("%s: breath from %.0f to %.0f Pa and back, %.0f %% a second (%.0f s each way). Pressures where the low\n"
                     "register starts (held 50 ms), where it breaks upwards, where it returns coming down, and its pitch at\n"
                     "start and break. f: fades out instead of breaking. Down to: the softest it holds coming down. Squeaks: other\nregisters (resonance@Pa) below the start.\n\n  note   fingering   starts   breaks   ratio   returns  down to   pitch at start  at break   span  squeaks\n",
                     g.name.c_str(), lo, hi, 100.0 * perSecond, sweep);
        for (const auto& c : chartFor (g.chart))
        {
            const auto open = c.openness (g);
            const auto res = resonances (g, open, lowestNote (g) * 0.6, 8000.0);
            if (res.empty())
                continue;
            const auto name = noteName (res[0] * std::pow (2.0, (c.reg - 1)));
            if (wanted.isEmpty() ? c.reg != 1 : ! (wanted.contains (juce::String (name)) || wanted.contains (juce::String (c.holePattern (g)))))
                continue;
            const size_t base = (size_t) (c.reg - 1);  // The resonance this chart note plays (vented second-octave notes: 2)
            auto pressureAt = [=] (double t)
            {
                if (t < sweep) return lo * std::pow (hi / lo, t / sweep);
                return hi * std::pow (lo / hi, std::min (1.0, (t - sweep) / sweep));
            };
            const auto out = playGesture (g, voicing, open, pressureAt, 2.0 * sweep, rate);
            // The register every 10 ms (0 = none clear), and the pitch against the played resonance.
            struct Frame { double p; int reg; double cents; bool rising; };
            std::vector<Frame> frames;
            const auto window = (size_t) (0.04 * rate);
            for (double t = 0.12; t < 2.0 * sweep - 0.01; t += 0.01)
            {
                const auto end = (size_t) (t * rate);
                int reg = 0;
                double f = 0.0;
                if (levelDb (out, end - window, end) > -45.0)
                {
                    const auto length = (size_t) (0.1 * rate + rate / 120.0) + 4;  // What measurePitch needs
                    const std::vector<float> chunk (out.begin() + (long) (end - length), out.begin() + (long) end);
                    double clarity = 0.0;
                    f = measurePitch (chunk, rate, clarity);
                    for (size_t r = 0; f > 0.0 && clarity > 0.8 && r < res.size(); ++r)
                        if (std::abs (1200.0 * std::log2 (f / res[r])) < 80.0)
                            reg = (int) r + 1;
                }
                frames.push_back ({ pressureAt (t - 0.03), reg, f > 0.0 ? 1200.0 * std::log2 (f / res[base]) : 0.0, t < sweep });
            }
            for (int k = 3; k < argc; ++k)
                if (juce::String (argv[k]) == "trace")
                    for (size_t i = 0; i < frames.size(); i += 25)
                        std::printf ("    %s %6.0f Pa  register %d  %+5.0f c\n", frames[i].rising ? "up  " : "down", frames[i].p, frames[i].reg, frames[i].cents);
            // The note's main stretch each way: the longest run on its resonance, bridging gaps under 30 ms.
            auto longestRun = [&] (bool rising)
            {
                size_t bestFrom = 0, bestTo = 0, from = 0, gap = 0;
                bool inRun = false;
                for (size_t i = 0; i < frames.size(); ++i)
                {
                    if (frames[i].rising != rising) continue;
                    const bool on = frames[i].reg == (int) base + 1;
                    if (on && ! inRun) { inRun = true; from = i; }
                    if (on) gap = 0;
                    else if (inRun && ++gap > 3) inRun = false;
                    if (inRun && on && i - from > bestTo - bestFrom) { bestFrom = from; bestTo = i; }
                }
                return std::make_pair (bestFrom, bestTo);
            };
            const auto [upFrom, upTo] = longestRun (true);
            const auto [downFrom, downTo] = longestRun (false);
            if (upTo <= upFrom)
            {
                std::printf ("  %-5s  %s  doesn't play\n", name.c_str(), c.holePattern (g).c_str());
                continue;
            }
            // Broken upwards if the next frames play a higher resonance.
            int after = 0;
            for (size_t i = upTo + 1; i < frames.size() && i < upTo + 8 && frames[i].rising; ++i)
                after = std::max (after, frames[i].reg);
            const bool broke = after > (int) base + 1;
            // Pitch a little above the start (a note that has just begun is sharp until it builds up) and a little below
            // the break, as the swells' measured ones (WhistleCheck swell): their ends are transients.
            auto pitchBetween = [&] (double fromPa, double toPa)
            {
                std::vector<double> cents;
                for (size_t i = upFrom; i <= upTo; ++i)
                    if (frames[i].p >= fromPa && frames[i].p <= toPa && frames[i].reg == (int) base + 1) cents.push_back (frames[i].cents);
                std::sort (cents.begin(), cents.end());
                return cents.empty() ? 0.0 : cents[cents.size() / 2];
            };
            const double startPitch = pitchBetween (1.1 * frames[upFrom].p, 1.2 * frames[upFrom].p);
            const double breakPitch = pitchBetween (0.85 * frames[upTo].p, 0.95 * frames[upTo].p);
            // Where the low register ends going up: a break (a higher register follows), or it fades (f) to no clear note.
            char breaks[16] = "-", ratio[16] = "-", returns[16] = "-";
            if (frames[upTo].rising && upTo + 1 < frames.size() && frames[upTo + 1].rising)
            {
                std::snprintf (breaks, sizeof (breaks), broke ? "%.0f" : "%.0f f", frames[upTo].p);
                std::snprintf (ratio, sizeof (ratio), "%.2f", frames[upTo].p / frames[upFrom].p);
            }
            char lowest[16] = "-";  // The softest it holds coming down
            if (downTo > downFrom)
            {
                std::snprintf (returns, sizeof (returns), "%.0f", frames[downFrom].p);
                std::snprintf (lowest, sizeof (lowest), "%.0f", frames[downTo].p);
            }
            // Squeaks: another register held 50 ms or more below the start, going up or coming down.
            juce::String squeaks;
            for (int pass = 0; pass < 2; ++pass)
            {
                int run2 = 0, reg2 = 0;
                for (size_t i = 0; i < frames.size(); ++i)
                {
                    const bool below = pass == 0 ? frames[i].rising && i < upFrom : ! frames[i].rising && i > downTo;
                    const int r = below && frames[i].reg > 0 && frames[i].reg != (int) base + 1 ? frames[i].reg : 0;
                    run2 = r != 0 && r == reg2 ? run2 + 1 : (r != 0 ? 1 : 0);
                    reg2 = r;
                    if (run2 == 5) squeaks << " " << r << "@" << juce::String (frames[i].p, 0);
                }
            }
            std::printf ("  %-5s  %s  %6.0f   %6s   %5s   %6s  %6s     %+5.0f c       %+5.0f c    %4.0f c  %s\n", name.c_str(), c.holePattern (g).c_str(),
                         frames[upFrom].p, breaks, ratio, returns, lowest, startPitch, breakPitch, breakPitch - startPitch, squeaks.toRawUTF8());
        }
        return 0;
    }

    if (mode == "tongue")  // tongue [preset] [p=<Pa>]: repeated tonguing with 10, 20 and 40 ms gaps
    {
        const auto index = (size_t) (argc > 2 ? presetArg (argv[2]) : 0);
        auto g = presets()[index];
        windwayArgs (argc, argv, 3, g);
        auto voicing = presetVoicing (index);
        windwayNoiseArg (argc, argv, voicing);
        jetVoicingArgs (argc, argv, 3, voicing);
        voicing.vortexLoss *= vortexArg;
        voicing.windwayMass = windwayMass;
        voicing.windwayFriction = windwayFriction;
        double pressure = 700.0;
        for (int i = 3; i < argc; ++i)
            if (juce::String (argv[i]).startsWith ("p="))
                pressure = juce::String (argv[i]).fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
        std::printf ("%s at %.0f Pa: a note, then four more tongued after a gap with no breath (hard tongue: 2 ms\n"
                     "steps). Per gap length: how far the sound falls in the gap, and how long each re-attack takes to\n"
                     "reach 90 %% of the steady level (2 ms windows). The first note is a fresh start.\n\n", g.name.c_str(), pressure);
        std::printf ("  fingering   fresh   gap 10 ms: dip / re-attack   gap 20 ms           gap 40 ms\n");

        constexpr double rate = 48000.0, noteLength = 0.25;
        for (const auto& c : lowRegister (g))
        {
            std::printf ("  %s  ", c.holePattern (g).c_str());
            bool first = true;
            for (double gap : { 0.010, 0.020, 0.040 })
            {
                const double period = noteLength + gap;
                auto pressureAt = [=] (double t) { return std::fmod (t, period) < noteLength && t < 5.0 * period ? pressure : 0.0; };
                const auto out = playGesture (g, voicing, c.openness (g), pressureAt, 5.0 * period + 0.05, rate);

                const auto window = (size_t) (0.002 * rate);
                const auto noteEnd = (size_t) (noteLength * rate);
                const double steady = levelDb (out, noteEnd - (size_t) (0.05 * rate), noteEnd);
                auto attack = [&] (double start)
                {
                    for (auto i = (size_t) (start * rate); i + window < out.size(); i += window)
                        if (levelDb (out, i, i + window) >= steady + 20.0 * std::log10 (0.9))
                            return ((double) i + (double) window) / rate - start;
                    return 9.999;
                };
                if (first)
                {
                    std::printf ("%5.0f ms   ", attack (0.0) * 1000.0);
                    first = false;
                }
                double dip = 0.0, reattack = 0.0;
                for (int k = 1; k < 5; ++k)
                {
                    const double start = k * period;
                    dip += levelDb (out, (size_t) ((start - 0.004) * rate), (size_t) (start * rate)) - steady;
                    reattack += attack (start);
                }
                std::printf ("%+5.0f dB / %3.0f ms     ", dip / 4.0, reattack / 4.0 * 1000.0);
            }
            std::printf ("\n");
        }
        return 0;
    }

    if (mode == "passive")  // passive [preset] [wallloss=x]: the time-domain bore against the frequency-domain calculation, jet off
    {
        const auto index = (size_t) (argc > 2 ? presetArg (argv[2]) : 0);
        auto g = presets()[index];
        for (int i = 3; i < argc; ++i)
            if (juce::String (argv[i]).startsWith ("wallloss="))
                g.wallLoss = juce::String (argv[i]).fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
        std::printf ("%s: passive resonances (jet off). An impulse at the window; the model's admittance U/p there\n"
                     "against Acoustics' 1/Z. Per resonance: frequency (Acoustics), the model's offset in cents,\n"
                     "Q (Acoustics / model) and the model's peak height relative to Acoustics (dB).\n\n", g.name.c_str());

        constexpr double hostRate = 48000.0, rate = 2.0 * hostRate;  // The model runs at twice the host rate
        constexpr int order = 17;
        constexpr size_t size = (size_t) 1 << order;

        // Peak of a sampled magnitude curve near index i: refined frequency, peak value, and Q from the half-power width.
        struct Peak { double hz, height, q; };
        auto describe = [] (const std::vector<double>& freq, const std::vector<double>& mag, size_t i)
        {
            const double l = std::log (mag[i - 1]), m = std::log (mag[i]), r = std::log (mag[i + 1]);
            const double denom = l - 2.0 * m + r;
            const double offset = denom < 0.0 ? 0.5 * (l - r) / denom : 0.0;
            const double hz = freq[i] + offset * (freq[i + 1] - freq[i - 1]) * 0.5;
            const double half = mag[i] / std::sqrt (2.0);
            size_t lo = i, hi = i;
            while (lo > 0 && mag[lo] > half) --lo;
            while (hi + 1 < mag.size() && mag[hi] > half) ++hi;
            return Peak { hz, mag[i], hz / std::max (1.0e-9, freq[hi] - freq[lo]) };
        };

        juce::dsp::FFT fft (order);
        for (const auto& c : chartFor (g.chart))
        {
            const auto open = c.openness (g);
            WhistleModel model;
            applyTestArgs (model);
            model.setGeometry (g);
            model.prepare (hostRate);
            model.setControls (controlsFor (open));  // No breath: the jet does nothing
            std::vector<float> settle ((size_t) (0.01 * hostRate), 0.0f);
            model.render (settle.data(), (int) settle.size());

            std::vector<float> flow, sink (1, 0.0f);
            flow.reserve (size + 4);
            model.windowFlowLog = &flow;
            model.testSource = 1.0f;  // 1 Pa for one host sample = two internal samples
            model.render (sink.data(), 1);
            model.testSource = 0.0f;
            while (flow.size() < size)
                model.render (sink.data(), 1);

            std::vector<std::complex<float>> in (size), out (size);
            for (size_t i = 0; i < size; ++i)
                in[i] = flow[i];
            fft.perform (in.data(), out.data(), false);

            std::vector<double> freq, modelMag;
            for (size_t i = 0; i < size / 2; ++i)
            {
                const double hz = (double) i * rate / (double) size;
                const auto source = 1.0 + std::exp (std::complex<double> (0.0, -2.0 * juce::MathConstants<double>::pi * hz / rate));  // The 2-sample pulse
                freq.push_back (hz);
                modelMag.push_back (std::abs (std::complex<double> (out[i]) / source) + 1.0e-30);
            }

            std::printf ("  %-8s %s", c.name, c.holePattern (g).c_str());
            const auto expected = resonances (g, open, lowestNote (g) * 0.7, 5000.0);
            for (size_t r = 0; r < std::min<size_t> (3, expected.size()); ++r)
            {
                // Acoustics' peak, sampled finely around its resonance.
                std::vector<double> af, am;
                for (double cents = -150.0; cents <= 150.0; cents += 0.5)
                {
                    af.push_back (expected[r] * std::pow (2.0, cents / 1200.0));
                    am.push_back (1.0 / std::abs (windowImpedance (g, open, af.back())));
                }
                const auto a = describe (af, am, (size_t) (std::max_element (am.begin() + 1, am.end() - 1) - am.begin()));

                // The model's highest admittance peak within 150 cents.
                size_t best = 0;
                for (size_t i = 1; i + 1 < freq.size(); ++i)
                    if (freq[i] > a.hz * 0.917 && freq[i] < a.hz * 1.09 && (best == 0 || modelMag[i] > modelMag[best]))
                        best = i;
                const auto m = describe (freq, modelMag, best);
                std::printf ("   %6.0f Hz %+4.0f c Q %3.0f/%3.0f %+5.1f dB", a.hz, 1200.0 * std::log2 (m.hz / a.hz), a.q, m.q,
                             20.0 * std::log10 (m.height / a.height));
            }
            std::printf ("\n");
        }
        return 0;
    }

    if (mode == "step")  // step <preset> note=<low-register note> p=<Pa> [peak=<x>] [peakms=<ms>] [rise=<ms>] [seconds=<s>] [instrument=] [voicing options] wav=<prefix>
    {
        // A note blown from silence with a breath shaped like an attack: up to peak x p in rise ms, held for peakms,
        // then easing to p (30 ms), as a tongued attack's breath does (Real-examples/Golden-pressure-7-attacks-*:
        // peaks of 1-2.3 x). peak=1 is a plain step. The sound is saved for tools/partials.py-style analysis.
        const auto index = (size_t) presetArg (argv[2]);
        auto g = presets()[index];
        instrumentGeometryArg (argc, argv, 3, g);
        windwayArgs (argc, argv, 3, g);
        auto voicing = presetVoicing (index);
        instrumentVoicingArg (argc, argv, 3, voicing);
        jetVoicingArgs (argc, argv, 3, voicing);
        voicing.vortexLoss *= vortexArg;
        juce::String noteText = "D5";
        double pressure = 600.0, peak = 1.0, peakMs = 40.0, riseMs = 2.0, seconds = 0.6;
        for (int i = 3; i < argc; ++i)
        {
            const juce::String arg (argv[i]);
            const auto value = arg.fromFirstOccurrenceOf ("=", false, false);
            if (arg.startsWith ("note=")) noteText = value;
            if (arg.startsWith ("p=")) pressure = value.getDoubleValue();
            if (arg.startsWith ("peak=")) peak = value.getDoubleValue();
            if (arg.startsWith ("peakms=")) peakMs = value.getDoubleValue();
            if (arg.startsWith ("rise=")) riseMs = value.getDoubleValue();
            if (arg.startsWith ("seconds=")) seconds = value.getDoubleValue();
        }
        const double lowest = lowestNote (g);
        const ChartFingering* chartNote = nullptr;
        for (const auto& c : chartFor (g.chart))
        {
            const auto res = resonances (g, c.openness (g), lowest * 0.6, 8000.0);
            if (c.reg == 1 && ! res.empty() && juce::String (noteName (res[0])) == noteText) { chartNote = &c; break; }
        }
        if (chartNote == nullptr) { std::printf ("step: no low-register chart note %s\n", noteText.toRawUTF8()); return 1; }
        const double rise = riseMs * 0.001, hold = peakMs * 0.001;
        auto pressureAt = [=] (double t)
        {
            if (t < rise) return pressure * peak * t / rise;
            if (t < rise + hold) return pressure * peak;
            return pressure + pressure * (peak - 1.0) * std::exp (-(t - rise - hold) / 0.03);
        };
        constexpr double rate = 48000.0;
        // swing=1: the jet at the edge every 10 ms: its largest swing off the edge (half-widths), and the mean of
        // sech^2 of it, the share of its small-signal response left (1 = not saturated): what a weaker register
        // riding on a strong one gets of the jet's amplification.
        bool logSwing = false;
        for (int i = 3; i < argc; ++i)
            if (juce::String (argv[i]) == "swing=1") logSwing = true;
        std::vector<float> log;
        const auto out = playGesture (g, voicing, chartNote->openness (g), pressureAt, seconds, rate, logSwing ? &log : nullptr);
        std::printf ("%s: %s at %.0f Pa, peak %.2f x for %.0f ms, rise %.0f ms\n", g.name.c_str(), noteText.toRawUTF8(), pressure, peak, peakMs, riseMs);
        if (logSwing && ! log.empty())
        {
            const double perSecond = (double) (log.size() / 4) / seconds;
            const auto window = (size_t) (0.01 * perSecond);
            std::printf ("  ms    breath   swing  response\n");
            for (size_t start = 0; start + window <= log.size() / 4; start += window)
            {
                double largest = 0.0, response = 0.0;
                for (size_t i = start; i < start + window; ++i)
                {
                    const double x = log[i * 4];
                    largest = std::max (largest, std::abs (x));
                    response += 1.0 / (std::cosh (x) * std::cosh (x));
                }
                const double t = (double) start / perSecond;
                std::printf ("  %4.0f  %6.0f  %6.2f  %6.2f\n", t * 1000.0, pressureAt (t), largest, response / (double) window);
            }
        }
        saveWavArg (argc, argv, "step", out, rate);
        return 0;
    }

    if (mode == "attack")  // attack [preset] [mass= friction= windway=]: how fast notes build up, tongued
    {
        const auto index = (size_t) (argc > 2 ? presetArg (argv[2]) : 0);
        auto g = presets()[index];
        windwayArgs (argc, argv, 3, g);
        auto voicing = presetVoicing (index);  // With its breath noise, which seeds the note as in the app
        windwayNoiseArg (argc, argv, voicing);
        voicing.windwayMass = windwayMass;
        voicing.windwayFriction = windwayFriction;
        std::printf ("%s, windway %.0f mm, mass %.2f, friction %.2f, breath noise %.2f\n", g.name.c_str(), g.windwayLength * 1000.0, windwayMass,
                     windwayFriction, voicing.breathNoise);
        std::printf ("  Breath steps to the pressure in 2 ms (a hard tongued attack). Times from the step to reach\n"
                     "  10 %% and 90 %% of the note's steady level (RMS in 2 ms windows), and the steady level.\n");
        std::printf ("  fingering   pressure    10 %%     90 %%    level\n");

        constexpr double rate = 48000.0;
        const auto window = (size_t) (rate * 0.002);
        for (const auto& c : lowRegister (g))
        {
            for (double pressure : { 300.0, 1500.0 })
            {
                WhistleModel model;
                applyTestArgs (model);
                model.setGeometry (g);
                model.prepare (rate);
                model.setVoicing (voicing);
                auto controls = controlsFor (c.openness (g));
                controls.mouthPressure = (float) pressure;  // Reached in one 2 ms ramp, as from one sensor frame
                model.setControls (controls);
                std::vector<float> out ((size_t) (rate * 0.3), 0.0f);
                model.render (out.data(), (int) out.size());

                std::vector<double> rms;
                for (size_t start = 0; start + window <= out.size(); start += window)
                {
                    double sum = 0.0;
                    for (size_t i = start; i < start + window; ++i)
                        sum += (double) out[i] * out[i];
                    rms.push_back (std::sqrt (sum / (double) window));
                }
                double steady = 0.0;  // Average of the last 50 ms
                for (size_t i = rms.size() - 25; i < rms.size(); ++i)
                    steady += rms[i] / 25.0;
                auto reach = [&] (double share)
                {
                    for (size_t i = 0; i < rms.size(); ++i)
                        if (rms[i] >= share * steady)
                            return (double) (i + 1) * 2.0;  // ms, end of the window
                    return 0.0;
                };
                std::printf ("  %s  %6.0f Pa  %5.0f ms %5.0f ms  %6.1f dB\n", c.holePattern (g).c_str(), pressure, reach (0.1), reach (0.9),
                             20.0 * std::log10 (steady + 1e-12));
            }
        }
        return 0;
    }

    if (mode == "noise")  // noise [preset] [noise=0-1] [direct=0-1] [wav=file]: breath noise vs. tone, and a crescendo
    {
        const auto index = (size_t) (argc > 2 ? presetArg (argv[2]) : 0);
        const auto& g = presets()[index];
        auto voicing = presetVoicing (index);
        float direct = 0.0f, noiseBand = 0.08f, pulse = 0.8f;
        juce::String wavPath;
        for (int i = 3; i < argc; ++i)
        {
            const juce::String arg (argv[i]);
            const auto value = arg.fromFirstOccurrenceOf ("=", false, false);
            if (arg.startsWith ("noise=")) voicing.breathNoise = value.getFloatValue();
            if (arg.startsWith ("direct=")) direct = value.getFloatValue();
            if (arg.startsWith ("band=")) noiseBand = value.getFloatValue();
            if (arg.startsWith ("pulse=")) pulse = value.getFloatValue();
            if (arg.startsWith ("wav=")) wavPath = value;
        }

        constexpr double rate = 48000.0;
        auto makeModel = [&]
        {
            auto model = std::make_unique<WhistleModel>();
            applyTestArgs (*model);
            model->setGeometry (g);
            model->prepare (rate);
            model->jetStrouhal = voicing.jetStrouhal;
            model->jetConvection = voicing.jetConvection;
            model->breathNoise = voicing.breathNoise;
            model->directNoise = direct;
            model->noiseStrouhal = noiseBand;
            model->noisePulsing = pulse;
            return model;
        };

        constexpr int fftOrder = 14, fftSize = 1 << fftOrder;
        juce::dsp::FFT fft (fftOrder);
        std::printf ("%s, breath noise %.2f, direct %.2f\n", g.name.c_str(), voicing.breathNoise, direct);

        for (int semitones : { 0, 5 })
        {
            const ChartFingering* fingering = nullptr;
            for (const auto& c : chartFor (g.chart))
                if (std::abs (c.semitones - semitones) < 1.0e-6 && c.reg == 1 && fingering == nullptr)
                    fingering = &c;
            const double target = lowestNote (g) * std::pow (2.0, semitones / 12.0);
            std::printf ("  %s (%s, %.0f Hz):\n", fingering->name, fingering->holePattern (g).c_str(), target);

            for (double pressure : { 60.0, 120.0, 200.0, 300.0, 500.0, 800.0, 1200.0, 2000.0 })
            {
                auto model = makeModel();
                auto controls = controlsFor (fingering->openness (g));
                std::vector<float> out ((size_t) (rate * 0.8), 0.0f);
                for (int at = 0; at < (int) out.size(); at += 96)
                {
                    controls.mouthPressure = (float) (pressure * std::min (1.0, at / (rate * 0.04)));
                    model->setControls (controls);
                    model->render (out.data() + at, std::min (96, (int) out.size() - at));
                }

                // Spectrum of the last ~0.34 s.
                std::vector<float> data ((size_t) fftSize * 2, 0.0f);
                double rms = 0.0;
                for (int i = 0; i < fftSize; ++i)
                {
                    const float x = out[out.size() - (size_t) fftSize + (size_t) i];
                    rms += (double) x * x;
                    data[(size_t) i] = x * (0.5f - 0.5f * std::cos (2.0f * juce::MathConstants<float>::pi * (float) i / (fftSize - 1)));
                }
                fft.performFrequencyOnlyForwardTransform (data.data(), true);
                const double binHz = rate / fftSize;
                auto db = [] (double v) { return 20.0 * std::log10 (v + 1e-12); };

                // Strongest spectral peak (the tone, or the strongest resonance of an airy note), and how far the
                // noise between the peak's harmonics (1-8 kHz, median) lies below it.
                int peak = (int) (200.0 / binHz);
                for (int b = peak; b < (int) (5000.0 / binHz); ++b)
                    if (data[(size_t) b] > data[(size_t) peak])
                        peak = b;
                const double f = peak * binHz;
                std::vector<double> between;
                for (int b = (int) (1000.0 / binHz); b < (int) (8000.0 / binHz); ++b)
                {
                    const double harmonic = b * binHz / f;
                    if (std::abs (harmonic - std::round (harmonic)) > 0.25)
                        between.push_back (data[(size_t) b]);
                }
                std::nth_element (between.begin(), between.begin() + (long) between.size() / 2, between.end());
                const double snr = db (data[(size_t) peak]) - db (between[between.size() / 2]);
                std::printf ("    %5.0f Pa  level %6.1f dBFS  peak %6.0f Hz %-4s  %5.1f dB above the noise between its harmonics%s\n", pressure,
                             10.0 * std::log10 (rms / fftSize + 1e-20), f, noteName (f).c_str(), snr, snr < 25.0 ? "  (airy, no clear tone)" : "");
            }
        }

        if (wavPath.isNotEmpty())
        {
            // Crescendo on the second fingering: from silence through the airy whoosh into the tone, then held.
            const ChartFingering* fingering = nullptr;
            for (const auto& c : chartFor (g.chart))
                if (std::abs (c.semitones - 5.0) < 1.0e-6 && fingering == nullptr)
                    fingering = &c;
            auto model = makeModel();
            auto controls = controlsFor (fingering->openness (g));
            std::vector<float> out ((size_t) (rate * 6.0), 0.0f);
            for (int at = 0; at < (int) out.size(); at += 96)
            {
                controls.mouthPressure = (float) (1200.0 * std::min (1.0, at / (rate * 5.0)));
                model->setControls (controls);
                model->render (out.data() + at, std::min (96, (int) out.size() - at));
            }
            juce::AudioBuffer<float> buffer (1, (int) out.size());
            buffer.copyFrom (0, 0, out.data(), (int) out.size());
            const juce::File file = juce::File::getCurrentWorkingDirectory().getChildFile (wavPath);
            file.deleteFile();
            std::unique_ptr<juce::OutputStream> stream = std::make_unique<juce::FileOutputStream> (file);
            juce::WavAudioFormat wav;
            if (auto writer = wav.createWriterFor (stream, juce::AudioFormatWriterOptions().withSampleRate (rate).withNumChannels (1).withBitsPerSample (24)))
                writer->writeFromAudioSampleBuffer (buffer, 0, buffer.getNumSamples());
            std::printf ("Saved %s (0 to 1200 Pa over 5 s on %s)\n", file.getFullPathName().toRawUTF8(), fingering->name);
        }
        return 0;
    }

    if (mode == "scale")  // scale [preset]: the test scale the app plays (pressure per note, found with the model)
    {
        const auto index = (size_t) (argc > 2 ? presetArg (argv[2]) : 0);
        auto g = presets()[index];
        auto scaleVoicing = presetVoicing (index);
        for (int i = 4; i < argc; ++i)  // edge=<mm> noise=<0-1>: try voicing changes
        {
            const juce::String arg (argv[i]);
            const double value = arg.fromFirstOccurrenceOf ("=", false, false).getDoubleValue();
            if (arg.startsWith ("edge=")) g.edgeOffset = value * 0.001;
            if (arg.startsWith ("noise=")) scaleVoicing.breathNoise = (float) value;
        }
        windwayArgs (argc, argv, 3, g);
        scaleVoicing.windwayMass = windwayMass;
        scaleVoicing.windwayFriction = windwayFriction;
        jetVoicingArgs (argc, argv, 3, scaleVoicing);
        scaleVoicing.vortexLoss *= vortexArg;
        const double lowest = lowestNote (g);
        const auto planStart = juce::Time::getMillisecondCounterHiRes();
        const auto steps = planScale (g, scaleVoicing, lowest);
        std::printf ("%s: %d notes, planned in %.0f ms\n", g.name.c_str(), (int) steps.size(), juce::Time::getMillisecondCounterHiRes() - planStart);
        // Play it exactly as the app does (same timing and breath envelope), measure every note, and save a WAV.
        constexpr double rate = 48000.0;
        std::vector<float> out;
        const auto played = playScale (g, scaleVoicing, steps, rate, &out);
        for (size_t i = 0; i < steps.size(); ++i)
        {
            const double f = played[i];
            const double target = lowest * std::pow (2.0, std::round (12.0 * std::log2 (f > 0.0 ? f / lowest : 1.0)) / 12.0);
            std::printf ("  %-5s  %5.0f Pa  planned %+4.0f c   played %s\n", steps[i].name.c_str(), steps[i].pressure, steps[i].cents,
                         f > 0.0 ? (noteName (f) + " " + std::to_string ((int) std::lround (1200.0 * std::log2 (f / target))) + " c").c_str() : "-");
        }
        {
            // How loud the scale is (with the voicing's output level): the power average of the 50 ms blocks that
            // sound (within 30 dB of the loudest), for matching the presets' levels.
            const size_t block = (size_t) (0.05 * rate);
            std::vector<double> powers;
            for (size_t i = 0; i + block <= out.size(); i += block)
            {
                double sum = 0.0;
                for (size_t k = i; k < i + block; ++k)
                    sum += (double) out[k] * out[k];
                powers.push_back (sum / (double) block);
            }
            const double loudest = powers.empty() ? 0.0 : *std::max_element (powers.begin(), powers.end());
            double total = 0.0, decibels = 0.0;
            int counted = 0;
            for (const double p : powers)
                if (p > loudest * 0.001)
                {
                    total += p;
                    decibels += 10.0 * std::log10 (p);
                    ++counted;
                }
            // The mean in dB weighs the soft low notes as much as the loud top ones (the power average follows the loudest).
            std::printf ("Level: %.1f dBFS mean in dB, %.1f dBFS power average, of the sounding scale (output level %+.1f dB)\n",
                         decibels / std::max (1, counted), 10.0 * std::log10 (total / std::max (1, counted) + 1.0e-20), scaleVoicing.outputGainDb);
        }

        if (argc > 3 && ! juce::String (argv[3]).containsChar ('='))  // A WAV file name, not an option
        {
            juce::AudioBuffer<float> buffer (1, (int) out.size());
            buffer.copyFrom (0, 0, out.data(), (int) out.size());
            const juce::File file = juce::File::getCurrentWorkingDirectory().getChildFile (argv[3]);
            file.deleteFile();
            std::unique_ptr<juce::OutputStream> stream = std::make_unique<juce::FileOutputStream> (file);
            juce::WavAudioFormat wav;
            if (auto writer = wav.createWriterFor (stream, juce::AudioFormatWriterOptions().withSampleRate (rate).withNumChannels (1).withBitsPerSample (24)))
                writer->writeFromAudioSampleBuffer (buffer, 0, buffer.getNumSamples());
            std::printf ("Saved %s\n", file.getFullPathName().toRawUTF8());
        }
        return 0;
    }

    if (mode == "notes")  // notes <preset> <pinch 0-1> [st=] [conv=]: the recorder's top notes with a given thumb opening
    {
        const auto presetIndex = (size_t) presetArg (argv[2]);
        auto g = presets()[presetIndex];
        strouhal = presetVoicing (presetIndex).jetStrouhal;
        const double pinch = juce::String (argv[3]).getDoubleValue();
        for (int i = 4; i < argc; ++i)
        {
            const juce::String arg (argv[i]);
            const float value = arg.fromFirstOccurrenceOf ("=", false, false).getFloatValue();
            if (arg.startsWith ("st=")) strouhal = value;
            if (arg.startsWith ("conv=")) convection = value;
        }
        std::printf ("thumb %.0f %% open, jet Strouhal %.3f, convection %.2f\n", pinch * 100.0, strouhal, convection);
        for (const auto& c : chartFor (g.chart))
        {
            if (c.semitones < 21)
                continue;
            auto open = c.openness (g);
            open.holes[0] = pinch;
            const double target = lowestNote (g) * std::pow (2.0, c.semitones / 12.0);
            const auto r = resonances (g, open, target * 0.8, target * 1.25);
            std::printf ("  %-8s resonance %+4.0f c   played:", c.name, r.empty() ? 0.0 : 1200.0 * std::log2 (r.front() / target));
            for (double p = 2000.0; p <= 5000.0; p += 500.0)
            {
                const double f = playOnce (g, open, p);
                if (f <= 0.0)
                    std::printf ("     -  ");
                else
                    std::printf (" %+6.0f ", 1200.0 * std::log2 (f / target));
            }
            std::printf ("   (2-5 kPa, cents from the note)\n");
        }
        return 0;
    }

    if (mode == "modes")  // modes <preset>: which resonance (register) each chart fingering plays as pressure rises
    {
        const auto g = presets()[(size_t) (argc > 2 ? presetArg (argv[2]) : 0)];
        const double pressures[] = { 300, 600, 1000, 1500, 2200, 3000, 4000, 5500, 7000, 8500 };
        std::printf ("\n%s: resonance played (1 = low register, 2 = octave, 3 = twelfth, 4 = double octave) and note\n  fingering  ", g.name.c_str());
        for (double p : pressures)
            std::printf ("%7.0f Pa  ", p);
        std::printf ("\n");
        for (const auto& c : chartFor (g.chart))
        {
            if (c.reg != 1)
                continue;
            const auto r = resonances (g, c.openness (g), 150.0, 8000.0);
            std::printf ("  %s  ", c.holePattern (g).c_str());
            for (double p : pressures)
            {
                const double f = playOnce (g, c.openness (g), p);
                int resonance = 0;  // 0 = not within 100 cents of any resonance
                for (size_t i = 0; i < r.size(); ++i)
                    if (f > 0.0 && std::abs (1200.0 * std::log2 (f / r[i])) < 100.0)
                        resonance = (int) i + 1;
                if (f <= 0.0)
                    std::printf ("    -       ");
                else
                    std::printf (" %d %-6s   ", resonance, noteName (f).c_str());
            }
            std::printf ("\n");
        }
        return 0;
    }

    if (mode == "sweep")  // sweep <preset> <hole> <pattern>: resonances while moving one hole
    {
        auto g = presets()[(size_t) presetArg (argv[2])];
        tuneToScale (g, lowestNote (g));
        const int hole = juce::String (argv[3]).getIntValue();
        const auto open = Openness::fromPattern (argv[4]);
        for (double x = 0.10; x <= g.boreLength - 0.01; x += 0.005)
        {
            g.holes[(size_t) hole].position = x;
            const auto r = resonances (g, open, 300.0, 3000.0);
            std::printf ("  %5.1f mm:", x * 1000.0);
            for (size_t i = 0; i < std::min<size_t> (3, r.size()); ++i)
                std::printf ("  %7.1f %-4s", r[i], noteName (r[i]).c_str());
            std::printf ("\n");
        }
        return 0;
    }

    if (mode == "head")  // head [preset]
    {
        const int index = argc > 2 ? presetArg (argv[2]) : 0;
        head (presets()[(size_t) juce::jlimit (0, (int) presets().size() - 1, index)]);
        return 0;
    }

    if (mode == "slide")  // slide <hole 1-6> <pressure>
    {
        slide (presets().front(), juce::jlimit (1, kNumHoles - 1, argc > 2 ? juce::String (argv[2]).getIntValue() : 3), argc > 3 ? juce::String (argv[3]).getDoubleValue() : 700.0);
        return 0;
    }

    if (mode == "play")
    {
        const int index = argc > 2 ? presetArg (argv[2]) : 0;
        for (int i = 3; i < argc; ++i)  // st=, q=, conv=
        {
            const juce::String arg (argv[i]);
            const float value = arg.fromFirstOccurrenceOf ("=", false, false).getFloatValue();
            if (arg.startsWith ("st=")) strouhal = value;
            if (arg.startsWith ("q=")) jetQ = value;
            if (arg.startsWith ("conv=")) convection = value;
            if (arg.startsWith ("stages=")) stages = (int) value;
        }
        auto g = presets()[(size_t) juce::jlimit (0, (int) presets().size() - 1, index)];
        windwayArgs (argc, argv, 3, g);
        std::printf ("jet: Strouhal %.3f, Q %.2f, convection %.2f, stages %d; windway mass %.2f, friction %.2f\n", strouhal, jetQ, convection,
                     stages, windwayMass, windwayFriction);
        play (g);
        return 0;
    }

    int presetIndex = -1;
    for (auto g : presets())
    {
        ++presetIndex;
        if (mode == "code" && argc > 2 && presetArg (argv[2]) != presetIndex)
            continue;  // code <index>: one preset only

        if (mode == "code")  // Retunes the presets to the played pitch and writes them into their files in Presets/ (rebuild after)
        {
            if (g.name.find ("(measured)") != std::string::npos)
            {
                std::printf ("  %s: measured, not tuned\n", g.name.c_str());
                continue;
            }
            // Whistles also get their head section shaped (the octaves); recorders and the Härjedalspipa keep their bores.
            if (g.name.ends_with (", holes L2-R4"))
                continue;  // The same instrument as its L1-R3 copy, which is the one in the file
            std::vector<PlayedNote> notes;
            tuneToPlayed (g, presetVoicing ((size_t) presetIndex), lowestNote (g), true, g.chart == FingeringChart::whistle, 4, &notes);
            std::printf ("  %s: played %.1f c rms; length %.5f, head %.4f long, %.5f at the window\n", g.name.c_str(),
                         playedRms (g, notes), g.boreLength, g.headLength, g.headDiameter);

            // Into its file in Presets/ (found by the name in it): the tuner's dimensions, everything else kept.
            const auto baseName = juce::String (g.name).upToLastOccurrenceOf (", holes L1-R3", false, false).toStdString();
            bool written = false;
            for (const auto& file : juce::File (WHISTLESIM_PRESET_DIR).findChildFiles (juce::File::findFiles, false, "*.whistle"))
            {
                std::string error;
                const Instrument blank;
                auto instrument = fromJson (file.loadFileAsString().toStdString(), error, &blank);
                if (! instrument || instrument->geometry.name != baseName)
                    continue;
                auto& out = instrument->geometry;
                out.boreLength = g.boreLength;
                out.headLength = g.headLength;
                out.headDiameter = g.headDiameter;
                out.headStraightLength = g.headStraightLength;
                out.holes = g.holes;
                written = file.replaceWithText (toJson (*instrument), false, false, "\n");
                std::printf ("    written to Presets/%s\n", file.getFileName().toRawUTF8());
                break;
            }
            if (! written)
                std::printf ("    NOT WRITTEN: no file in %s named \"%s\"\n", WHISTLESIM_PRESET_DIR, baseName.c_str());
            continue;
        }

        if (mode == "tune" || mode == "tunec")  // tunec: also tune cross-fingerings with hole sizes
        {
            const bool ok = tuneToScale (g, lowestNote (g), mode == "tunec");
            std::printf ("%s: %s\n  bore %.4f  holes (position/diameter)", g.name.c_str(), ok ? "tuned" : "DID NOT CONVERGE", g.boreLength);
            for (const auto& h : g.holes)
                std::printf ("  %.4f/%.4f", h.position, h.diameter);
            std::printf ("\n  ");
            for (const auto& c : chartFor (g.chart))
                std::printf ("%s %+.0f  ", c.name, predictedCents (g, c, lowestNote (g)));
            std::printf ("\n");
        }
        printTable (g);
    }
    return 0;
}
