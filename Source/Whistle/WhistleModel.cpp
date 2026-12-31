#include "WhistleModel.h"
#include "JetStability.h"

#include <algorithm>
#include <cmath>
#include <complex>

namespace whistle
{

namespace
{

constexpr float rho = (float) kAirDensity;
constexpr float c = (float) kSpeedOfSound;
constexpr double kMaxSectionLength = 0.03;
constexpr double kMaxHeadSectionLength = 0.008;  // Finer sections where a head section changes the diameter.
constexpr double kListenerDistance = 0.5;  // m in front of the window, for the radiation delays and level.
constexpr float kEdgeNoise = 0.15f;       // Edge pressure fluctuation at 20 m/s, as a fraction of rho U^2 (Breath noise 1)
constexpr float kDirectNoise = 1.0f;      // Share of the edge noise radiated straight from the window (at 1)
constexpr float kEddySwirl = 0.2f;        // A turbulent jet's velocity fluctuations, as a share of its speed (plane jets: 0.2-0.25)
constexpr float kEddyReynolds = 2000.0f;  // U h / nu where the eddies have half that strength (plane jets turn turbulent at 1000-3000)
constexpr float kEddiesDrawn = 2.0f;      // Eddies followed, against the number of the largest size
constexpr float kEddySpacing = 4.0f;      // Mean distance between eddies on one side of the jet, in their radii
constexpr float kMaxSlowdown = 3.0f;  // The slow jet's growth stops rising below a third of the reference speed
constexpr float kKinematicViscosity = (float) (kAirViscosity / kAirDensity);  // m^2/s

// Amplitude attenuation per metre from viscous and thermal wall losses at frequency hz (tube radius a), as in
// Acoustics (Keefe). The same boundary layers slow the sound down: the extra phase per metre equals this.
double wallAttenuation (double hz, double a, double wallLoss)
{
    const double omega = 2.0 * kPi * hz;
    return omega / kSpeedOfSound * 1.045 / (a * std::sqrt (kAirDensity * omega / kAirViscosity)) * wallLoss;
}

// A biquad (b0 b1 b2 a1 a2) for what the wall does to a wave over one section, on top of its delay length / c:
// exp(-(1 + j) alpha(f) length), loss and dispersion together. Both grow as sqrt(f), which a one-pole lowpass
// can't follow (it had a fraction of the loss at the notes' frequencies). Fitted over 150 Hz-6 kHz by
// linearised least squares (Levy), weighted for relative error, with one Sanathanan-Koerner pass to undo
// Levy's bias: within about +-6 % of the loss from 300 Hz to 4 kHz.
std::array<float, 5> fitWallLoss (double length, double a, double wallLoss, double rate)
{
    constexpr int kPoints = 80, n = 5;
    double x[n] = { 1.0, 0.0, 0.0, 0.0, 0.0 };
    for (int pass = 0; pass < 2; ++pass)
    {
        double normal[n][n + 1] {};
        for (int i = 0; i < kPoints; ++i)
        {
            const double hz = 150.0 * std::pow (6000.0 / 150.0, i / (kPoints - 1.0));
            const double alphaL = wallAttenuation (hz, a, wallLoss) * length;
            const std::complex<double> target = std::exp (std::complex<double> (-alphaL, -alphaL));
            const std::complex<double> z1 = std::polar (1.0, -2.0 * kPi * hz / rate), z2 = z1 * z1;
            const double weight = 1.0 / (std::abs (1.0 + x[3] * z1 + x[4] * z2) * std::max (alphaL, 1.0e-12));
            // Residual = row . (b0 b1 b2 a1 a2) - target, as real and imaginary parts.
            const std::complex<double> row[n] = { 1.0, z1, z2, -target * z1, -target * z2 };
            for (int part = 0; part < 2; ++part)
            {
                double r[n];
                const double t = weight * (part == 0 ? target.real() : target.imag());
                for (int k = 0; k < n; ++k)
                    r[k] = weight * (part == 0 ? row[k].real() : row[k].imag());
                for (int p = 0; p < n; ++p)
                {
                    for (int q = 0; q < n; ++q)
                        normal[p][q] += r[p] * r[q];
                    normal[p][n] += r[p] * t;
                }
            }
        }

        // Gauss-Jordan elimination with partial pivoting.
        for (int col = 0; col < n; ++col)
        {
            int pivot = col;
            for (int row = col + 1; row < n; ++row)
                if (std::abs (normal[row][col]) > std::abs (normal[pivot][col]))
                    pivot = row;
            for (int k = 0; k <= n; ++k)
                std::swap (normal[col][k], normal[pivot][k]);
            if (std::abs (normal[col][col]) < 1.0e-300)
                return { 1.0f, 0.0f, 0.0f, 0.0f, 0.0f };
            for (int row = 0; row < n; ++row)
            {
                if (row == col)
                    continue;
                const double factor = normal[row][col] / normal[col][col];
                for (int k = col; k <= n; ++k)
                    normal[row][k] -= factor * normal[col][k];
            }
        }
        for (int k = 0; k < n; ++k)
            x[k] = normal[k][n] / normal[k][k];
    }

    // Stable poles only (inside the stability triangle, with a margin); otherwise just the loss at 1 kHz.
    const bool stable = std::abs (x[4]) < 0.9999 && std::abs (x[3]) < 1.0 + x[4] - 1.0e-6;
    if (! stable || ! std::isfinite (x[0] + x[1] + x[2] + x[3] + x[4]))
        return { (float) std::exp (-wallAttenuation (1000.0, a, wallLoss) * length), 0.0f, 0.0f, 0.0f, 0.0f };
    return { (float) x[0], (float) x[1], (float) x[2], (float) x[3], (float) x[4] };
}
} // namespace

void WhistleModel::DelayLine::lagrange (float delay, int& m, std::array<float, 4>& h)
{
    // Value `delay` samples ago; the newest stored sample is 1 sample old.
    const int whole = (int) delay;
    m = whole - 1;
    const float f = delay - (float) m;  // In [1, 2)
    h[0] = -(f - 1.0f) * (f - 2.0f) * (f - 3.0f) / 6.0f;
    h[1] = f * (f - 2.0f) * (f - 3.0f) * 0.5f;
    h[2] = -f * (f - 1.0f) * (f - 3.0f) * 0.5f;
    h[3] = f * (f - 1.0f) * (f - 2.0f) / 6.0f;
}

float WhistleModel::DelayLine::read (float delay) const
{
    int m = 0;
    std::array<float, 4> h {};
    lagrange (delay, m, h);
    return read (m, h);
}

WhistleModel::WhistleModel()
{
    geometry = presets().front();
}

void WhistleModel::prepare (double hostSampleRate)
{
    hostRate = hostSampleRate;
    // The model needs ~96 kHz for accurate short delays (the bore's sections, the jet): at 44.1/48 kHz it runs at
    // twice the host rate and decimates; at 88.2 kHz and above it runs at the host rate.
    oversampling = hostSampleRate < 80000.0 ? 2 : 1;
    rate = oversampling * hostSampleRate;
    slowCoeff = (float) (1.0 - std::exp (-1.0 / (0.02 * rate)));
    lockCoeff = (float) (1.0 - std::exp (-1.0 / (0.005 * rate)));

    // Decimation lowpass (Blackman-windowed sinc) at ~0.45 of the host rate.
    const double cutoff = 0.225;  // Of the internal rate
    double sum = 0.0;
    for (int i = 0; i < kDecimatorTaps; ++i)
    {
        const double x = i - (kDecimatorTaps - 1) * 0.5;
        const double sinc = std::abs (x) < 1e-9 ? 2.0 * cutoff : std::sin (2.0 * kPi * cutoff * x) / (kPi * x);
        const double w = 0.42 - 0.5 * std::cos (2.0 * kPi * i / (kDecimatorTaps - 1)) + 0.08 * std::cos (4.0 * kPi * i / (kDecimatorTaps - 1));
        decimatorCoeffs[(size_t) i] = (float) (sinc * w);
        sum += sinc * w;
    }
    for (auto& v : decimatorCoeffs)
        v = (float) (v / sum);

    buildConfig (geometry, config);
    hasPending = false;
    for (auto& filter : holeFilters)
        filter.open = -1.0;
    resetState();
    current = target = {};
    rampRemaining = 0;
}

void WhistleModel::resetState()
{
    for (auto& d : right) d = {};
    for (auto& d : left) d = {};
    for (auto& f : lossRight) f = {};
    for (auto& f : lossLeft) f = {};
    for (auto& st : holeState)
        st.fill (0.0f);
    jetLine.fill (0.0f);
    noiseLow0 = noiseLow = noiseHigh = 0.0f;
    eddyCount = 0;
    nextEddy = 1.0f;
    jetFromEdge = 0.0f;
    noiseFilterCountdown = 0;
    for (auto& st : jetState)
        st.fill (0.0f);
    jetHighState.fill (0.0f);
    jetLowState.fill (0.0f);
    jetRollUpDc = 0.0f;
    jetHighLow1 = jetHighLow2 = 0.0f;
    jetFilterCountdown = 0;
    jetBoostLow = 0.0f;
    for (auto& r : radiation)
        r.fill (0.0f);
    for (auto& d : decimatorBuffer)
        d.fill (0.0f);
    lastRadiatedFlow = dcX1 = dcY1 = {};
    topPressure = lastSource = footX1 = footY1 = flowIntoBore = lastJetFlow = windowRadPressure = 0.0f;
    tapPosition.fill (0);
    tapRise.fill (0);
    tapFall.fill (0);
    for (auto& st : bodyState)
        st.fill (0.0f);
    windwaySpeed = slowJetSpeed = jetLock = 0.0f;
    levelState = 0.0f;
}

void WhistleModel::setVoicing (const Voicing& v)
{
    jetStrouhal = v.jetStrouhal;
    jetConvection = v.jetConvection;
    breathNoise = v.breathNoise;
    outputGainDb = v.outputGainDb;
    directNoise = v.directNoise;
    windwayMass = v.windwayMass;
    windwayFriction = v.windwayFriction;
    vortexLoss = v.vortexLoss;
    attackChiff = v.attackChiff;
    fingerGapDamping = v.fingerGapDamping;
    fingerMotionDamping = v.fingerMotionDamping;
    jetGain = v.jetGain;
    slowJetGrowth = v.slowJetGrowth;
    jetStages = limit (1, 2, v.jetStages);
    breathScale = v.breathScale;
    breathCurve = v.breathCurve;
    jetSpreading = v.jetSpreading;
    jetBend = v.jetBend;
    const bool newTaps = v.jetModel == 1 && (jetModel.load() != 1 || std::abs (jetCutoff.load() - v.jetCutoff) > 1.0e-6f);
    jetModel = v.jetModel;
    jetThinning = v.jetThinning;
    jetLowReynolds = v.jetLowReynolds;
    jetFlatAbove = v.jetFlatAbove;
    jetFlatBelow = v.jetFlatBelow;
    jetRollUp = v.jetRollUp;
    windowStretch = v.windowStretch;
    turbulentNoise = v.turbulentNoise;
    eddyPush = v.eddyPush;
    eddyNoise = v.eddyNoise;
    eddyStart = v.eddyStart;
    jetFlatTop = v.jetFlatTop;
    jetCutoff = v.jetCutoff;
    if (newTaps)
        setGeometry (getGeometry());  // Remake the jet's taps for the new cutoff
    fingerTap = v.fingerTap;
    fingerSoftness = v.fingerSoftness;
    bodyKnock = v.bodyKnock;
    bodyPitch = v.bodyPitch;
    bodyRing = v.bodyRing;
}

Voicing WhistleModel::getVoicing() const
{
    Voicing v;
    v.jetStrouhal = jetStrouhal.load();
    v.jetConvection = jetConvection.load();
    v.breathNoise = breathNoise.load();
    v.outputGainDb = outputGainDb.load();
    v.directNoise = directNoise.load();
    v.windwayMass = windwayMass.load();
    v.windwayFriction = windwayFriction.load();
    v.vortexLoss = vortexLoss.load();
    v.attackChiff = attackChiff.load();
    v.fingerGapDamping = fingerGapDamping.load();
    v.fingerMotionDamping = fingerMotionDamping.load();
    v.jetGain = jetGain.load();
    v.slowJetGrowth = slowJetGrowth.load();
    v.jetStages = jetStages.load();
    v.breathScale = breathScale.load();
    v.breathCurve = breathCurve.load();
    v.jetSpreading = jetSpreading.load();
    v.jetBend = jetBend.load();
    v.jetModel = jetModel.load();
    v.jetThinning = jetThinning.load();
    v.jetLowReynolds = jetLowReynolds.load();
    v.jetFlatAbove = jetFlatAbove.load();
    v.jetFlatBelow = jetFlatBelow.load();
    v.jetRollUp = jetRollUp.load();
    v.windowStretch = windowStretch.load();
    v.turbulentNoise = turbulentNoise.load();
    v.eddyPush = eddyPush.load();
    v.eddyNoise = eddyNoise.load();
    v.eddyStart = eddyStart.load();
    v.jetFlatTop = jetFlatTop.load();
    v.jetCutoff = jetCutoff.load();
    v.fingerTap = fingerTap.load();
    v.fingerSoftness = fingerSoftness.load();
    v.bodyKnock = bodyKnock.load();
    v.bodyPitch = bodyPitch.load();
    v.bodyRing = bodyRing.load();
    return v;
}

void WhistleModel::setGeometry (const Geometry& g)
{
    Config built;
    buildConfig (g, built);
    const SpinLock::ScopedLock lock (pendingLock);
    geometry = g;
    pending = built;
    hasPending = true;
}

void WhistleModel::buildConfig (const Geometry& g, Config& out) const
{
    out = {};

    // A section can't be shorter than the delay lines' 2 samples (7.2 mm at 96 kHz): a shorter one would play
    // as that long, which a 4 mm head blend once did, a measured Golden playing ~60 c flat. Head junctions and
    // splits that would make one are left out; the merged section gets the head's averaged area (below).
    const double shortestSection = 2.0 * kSpeedOfSound / rate;

    // Junction positions: window (0), each hole, foot (L); long stretches are split into short sections.
    std::vector<std::pair<double, int>> points { { 0.0, -1 } };
    const bool hasHead = g.headLength > shortestSection && g.headLength < g.boreLength - 0.01;
    if (hasHead)
        points.push_back ({ g.headLength, -1 });
    if (hasHead && g.headStraightLength >= shortestSection && g.headStraightLength <= g.headLength - shortestSection)
        points.push_back ({ g.headStraightLength, -1 });  // Where the straight part ends and the blend begins
    for (int i = 0; i < kNumHoles; ++i)
        if (g.holes[(size_t) i].enabled)
            points.push_back ({ limit (0.005, g.boreLength - 0.005, g.holes[(size_t) i].position), i });
    std::sort (points.begin(), points.end());
    points.push_back ({ g.boreLength, -1 });

    // Split into sections; on a very long bore, use longer sections so they fit in kMaxSegments.
    std::vector<std::pair<double, int>> junctions;
    for (double sectionScale = 1.0;; sectionScale *= 1.25)
    {
        junctions.clear();
        for (size_t i = 0; i + 1 < points.size(); ++i)
        {
            junctions.push_back (points[i]);
            const double span = points[i + 1].first - points[i].first;
            const bool inHead = hasHead && points[i].first < g.headLength;
            const int wanted = (int) std::ceil (span / ((inHead ? kMaxHeadSectionLength : kMaxSectionLength) * sectionScale));
            const int pieces = std::max (1, std::min (wanted, (int) std::floor (span / shortestSection)));
            for (int p = 1; p < pieces; ++p)
                junctions.push_back ({ points[i].first + span * p / pieces, -1 });
        }
        junctions.push_back (points.back());
        if ((int) junctions.size() - 1 <= kMaxSegments)
            break;
    }

    out.numSegments = std::min ((int) junctions.size() - 1, kMaxSegments);
    out.holeAt.fill (-1);

    const double footRadius = g.radiusAt (g.boreLength);
    for (int k = 0; k < out.numSegments; ++k)
    {
        const double x0 = junctions[(size_t) k].first, x1 = junctions[(size_t) k + 1].first;
        double length = x1 - x0;
        // The section's area is the one with the same inertance (the harmonic mean over its length): where the
        // bore changes within a section, at the head, the narrow part counts as it does for the air's mass. For a
        // straight or gently tapered section this is the area at its middle.
        double inverseArea = 0.0;
        constexpr int kAreaSamples = 16;
        for (int s = 0; s < kAreaSamples; ++s)
        {
            const double r = g.radiusAt (x0 + (s + 0.5) / kAreaSamples * (x1 - x0));
            inverseArea += 1.0 / (kPi * r * r) / kAreaSamples;
        }
        double a = std::sqrt (1.0 / inverseArea / kPi);

        // A tone hole's series length (negative) is shared by the sections on both sides of it. It is an inertance
        // only: shortening a section would also take away its volume, which near the middle of the bore (a pressure
        // maximum) raised the notes twice as much as Acoustics' series term. So the section's mass changes by the
        // share s and its volume stays: length sqrt(L (L + s)), area wider by L over that. The share changes a little
        // between closed and open (~0.36 and ~0.42 mm for a whistle's holes); the delays are fixed, so the halfway
        // value (within ~0.5 c of either).
        double series = 0.0;
        for (const int j : { k, k + 1 })
            if (j >= 1 && j < (int) junctions.size() - 1 && junctions[(size_t) j].second >= 0)
                series += 0.5 * g.holeSeriesLength (junctions[(size_t) j].second, 0.5);
        if (series != 0.0 && length + series > 0.0)
        {
            const double shortened = std::sqrt (length * (length + series));
            a *= std::sqrt (length / shortened);
            length = shortened;
        }

        // Open end correction 0.61 a (as in Acoustics). The foot's reflection lowpass already delays low
        // frequencies by a / c, there and back: that is a / 2 of extra length, so the section adds the rest.
        if (k == out.numSegments - 1)
            length += (0.6133 - 0.5) * footRadius;

        out.loss[(size_t) k] = fitWallLoss (length, a, g.wallLoss, rate);
        out.delay[(size_t) k] = (float) std::max (2.0, length / kSpeedOfSound * rate);
        DelayLine::lagrange (out.delay[(size_t) k], out.delayNewest[(size_t) k], out.delayWeights[(size_t) k]);
        out.area[(size_t) k] = (float) (kPi * a * a);
    }

    for (int j = 1; j < out.numSegments; ++j)
        out.holeAt[(size_t) j] = junctions[(size_t) j].second;
    for (int j = 0; j <= out.numSegments; ++j)
        out.junctionX[(size_t) j] = (float) junctions[(size_t) j].first;

    // Sound reaches a listener in front of the window later from points further down the tube.
    for (int j = 0; j <= out.numSegments; ++j)
    {
        const double x = junctions[(size_t) j].first;
        const double path = std::sqrt (kListenerDistance * kListenerDistance + x * x) - kListenerDistance;
        out.radiationDelay[(size_t) j] = (float) (path / kSpeedOfSound * rate);
    }

    for (int i = 0; i < kNumHoles; ++i)
    {
        const double b = 0.5 * g.holes[(size_t) i].diameter;
        const double area = kPi * b * b;
        const double outer = 0.5 * b;  // With rho c / A in parallel, this gives the radiation resistance rho w^2 / (4 pi c)
        out.holeInnerMass[(size_t) i] = kAirDensity * std::max (g.holeEffectiveLength (i) - outer, 0.0001) / area;
        out.holeOuterMass[(size_t) i] = kAirDensity * outer / area;
        out.holeRadiationResistance[(size_t) i] = kAirDensity * kSpeedOfSound / area;
        out.holeCompliance[(size_t) i] = area * std::max (g.wallThickness, 0.0003) / (kAirDensity * kSpeedOfSound * kSpeedOfSound);  // As in Acoustics
        // The finger as in the physical hole response (SensorResponse.h): the gap adds a chimney length
        // b^2 ln(R / b) / (2 d), R the fingertip's radius; air flows through it radially (Poiseuille between plates:
        // 12 mu (R - b) / (2 pi b d^3)).
        const double fingertip = std::max (0.008, 1.5 * b);
        out.holeGapHeight[(size_t) i] = b * b * std::log (fingertip / b) / (2.0 * g.holeEffectiveLength (i));
        out.holeGapViscous[(size_t) i] = 12.0 * kAirViscosity * (fingertip - b) / (2.0 * kPi * b);
    }

    // Window end: the air in the window (area Aw, effective length tw) is a mass the jet's pressure has to
    // move, in series with the bore. Open-end-like at low frequencies, nearly closed at high ones.
    out.windowArea = (float) g.windowArea();
    out.boreImpedance = (float) (kAirDensity * kSpeedOfSound / out.area[0]);
    // The window radiates like the holes: the outer part of its air mass (half its equivalent radius) in parallel
    // with rho c / Aw, which takes energy out (radiation resistance ~ rho w^2 / (4 pi c), growing with frequency
    // squared: it damps the high resonances that would otherwise ring at the harmonics of the second octave).
    const double windowRadius = std::sqrt (g.windowArea() / kPi);
    const double outerMass = kAirDensity * 0.5 * windowRadius / g.windowArea();
    const double inertance = kAirDensity * g.windowEffectiveLength() / g.windowArea();
    out.windowMassFull = (float) (inertance * 2.0 * rate / out.boreImpedance);
    out.windowMass = (float) ((inertance - outerMass) * 2.0 * rate / out.boreImpedance);
    const double windowR = kAirDensity * kSpeedOfSound / g.windowArea(), km = 2.0 * rate * outerMass;
    out.windowRadB0 = (float) (km * windowR / (windowR + km));  // Parallel mass and resistance, bilinear: (b0, -b0; 1, a1)
    out.windowRadA1 = (float) ((windowR - km) / (windowR + km));

    // Open foot: reflection -1 at low frequencies, falling above ka ~ 1.
    const double kf = std::tan (kSpeedOfSound / footRadius / (2.0 * rate));
    out.footB = (float) (kf / (1.0 + kf));
    out.footA = (float) ((1.0 - kf) / (1.0 + kf));
    out.bellClosesFoot = g.bellClosesFoot;

    out.windwayHeight = (float) g.windwayHeight;
    out.windwayLength = (float) g.windwayLength;
    out.windowLength = (float) g.windowLength;
    out.windowWidth = (float) g.windowWidth;
    out.edgeOffset = (float) g.edgeOffset;
    out.jetGrowthExponent = (float) (0.38 * g.windowLength / g.windwayHeight);  // Jet instability growth (alpha_i ~ 0.38/h)
    out.jetGrowth = std::exp (out.jetGrowthExponent);
    out.referenceJetSpeed = (float) (presetLowestNote (g) * g.windwayHeight / 0.02);
    out.dipoleLength = (float) (4.0 / kPi * std::sqrt (2.0 * g.windwayHeight * g.windowLength));

    // The theory's jet (jetModel 1), with the boundary layers of a jet at the lowest note's reference speed:
    // Blasius along the windway, at most fully developed flow.
    if (jetModel.load() == 1)
    {
        const double u = std::max (5.0, (double) out.referenceJetSpeed);
        const double theta = std::min (0.067 * g.windwayHeight, 0.664 * std::sqrt (kKinematicViscosity * g.windwayLength / u));
        const auto taps = jetImpulseResponse (g.windowLength / g.windwayHeight, theta / g.windwayHeight, out.jetTapStep, Config::kJetTaps,
                                              (double) jetCutoff.load());
        for (int k = 0; k < Config::kJetTaps; ++k)
        {
            // A half-Hann fade over the last quarter: the taps are cut where the response is near its end, and a hard
            // cut would leave a step in the spectrum.
            const double fade = k < Config::kJetTaps * 3 / 4 ? 1.0 : 0.5 + 0.5 * std::cos (kPi * (k - Config::kJetTaps * 3 / 4) / (Config::kJetTaps / 4.0));
            out.jetTaps[(size_t) k] = (float) (taps[(size_t) k] * fade);
        }
        out.jetTapsCutoff = jetCutoff.load();
    }
}

void WhistleModel::fingerLands (int hole, float speed)
{
    if (hole < 0 || hole >= kNumHoles || speed <= 0.0f)
        return;
    // The push builds up over the finger's approach (a faster finger takes less time) and ends in a third of that as
    // the soft fingertip stops against the rim: a smooth swell of air, not a click.
    const double radius = 0.5 * geometry.holes[(size_t) hole].diameter;
    const double riseSeconds = 0.001 * fingerSoftness.load (std::memory_order_relaxed) * limit (0.5, 2.0, 0.3 / (double) speed);
    tapPeakFlow[(size_t) hole] = (float) (kPi * radius * radius * speed);
    tapSpeed[(size_t) hole] = speed;
    tapRise[(size_t) hole] = std::max (2, (int) (riseSeconds * rate));
    tapFall[(size_t) hole] = std::max (2, (int) (riseSeconds * rate / 3.0));
    tapPosition[(size_t) hole] = 0;
}

float WhistleModel::tapShape (size_t hole) const
{
    const int position = tapPosition[hole], rise = tapRise[hole], fall = tapFall[hole];
    if (position >= rise + fall)
        return 0.0f;
    const float halfPi = 0.5f * (float) kPi;
    if (position < rise)
    {
        const float riseShape = std::sin (halfPi * (float) (position + 1) / (float) rise);
        return riseShape * riseShape;
    }
    const float fallShape = std::cos (halfPi * (float) (position - rise + 1) / (float) fall);
    return fallShape * fallShape;
}

void WhistleModel::setControls (const Controls& controls, double rampSeconds)
{
    target = controls;
    const int rampSamples = std::max (1, (int) (rampSeconds * rate));
    for (int i = 0; i < kNumHoles; ++i)
        opennessStep[(size_t) i] = (target.openness[(size_t) i] - current.openness[(size_t) i]) / (float) rampSamples;
    footStep = (target.footOpenness - current.footOpenness) / (float) rampSamples;
    pressureStep = (target.mouthPressure - current.mouthPressure) / (float) rampSamples;
    edgeStep = (target.edgeShift - current.edgeShift) / (float) rampSamples;
    spreadingStep = (target.spreadingShift - current.spreadingShift) / (float) rampSamples;
    noiseGainStep = (target.noiseGain - current.noiseGain) / (float) rampSamples;
    rampRemaining = rampSamples;
}

// Moves the jet's eddies on by one sample, lets new ones form, and sums what those at the edge do: `shove` (m) moves the
// jet aside there, `press` (Pa) is the pressure they add in the window.
void WhistleModel::followEddies (const Config& cfg, float speed, float turbulence, float halfWidth, float path, float& shove, float& press)
{
    const float meanSize = 0.4f * cfg.windwayHeight + 0.1f * cfg.windowLength;  // The turbulent jet's half-width at the edge
    const float share = jetConvection.load (std::memory_order_relaxed);  // They travel as the jet's waves do
    const float step = share * speed / (float) rate;                    // m per sample
    // An eddy is about as wide as it is long, so several sit side by side across the window and partly cancel.
    const float abreast = std::max (1.0f, cfg.windowWidth / (2.0f * meanSize));

    // Each size fills the jet, so there are ever more of the smaller ones ((L / s)^2 as many, L / s as many abreast).
    // Following them all would be slow: sizes are drawn evenly on a log scale and weighted to carry the same power.
    // None smaller than can be followed at this sample rate (above ~13 kHz).
    const float largest = 1.5f * meanSize, smallest = std::min (meanSize, std::max (meanSize / 6.0f, 1.2f * step));
    const float octaves = std::log (largest / smallest);
    const float weight = std::sqrt (octaves / kEddiesDrawn) / abreast;
    nextEddy -= kEddiesDrawn * step * 2.0f * abreast / (kEddySpacing * meanSize);
    while (nextEddy <= 0.0f)
    {
        std::uniform_real_distribution<float> uniform (0.0f, 1.0f);
        nextEddy -= std::log (std::max (1.0e-6f, uniform (rng)));
        if (eddyCount >= (int) eddies.size())
            continue;
        auto& eddy = eddies[(size_t) eddyCount++];
        eddy.position = step * uniform (rng);
        eddy.size = smallest * std::exp (octaves * uniform (rng));
        eddy.side = uniform (rng) < 0.5f ? -1.0f : 1.0f;  // The jet's two shear layers turn opposite ways
        eddy.swirl = weight * kEddySwirl * turbulence * std::min (1.0f, std::cbrt (eddy.size / meanSize)) * gauss (rng);
    }

    constexpr float kReach = 4.0f;  // Radii from the edge within which an eddy is felt there
    for (int i = 0; i < eddyCount;)
    {
        auto& eddy = eddies[(size_t) i];
        eddy.position += step;
        const float past = (eddy.position - path) / eddy.size;
        if (past > kReach)
        {
            eddy = eddies[(size_t) --eddyCount];
            continue;
        }
        if (past > -kReach)
        {
            // A vortex core going by: the velocity across the jet is first one way, then the other; the displacement
            // it leaves is the sum of that, one way only.
            const float bell = eddy.swirl * std::exp (-0.5f * past * past);
            const float miss = (jetFromEdge + eddy.side * halfWidth) / eddy.size;
            shove += eddy.size * bell;
            // The edge feels a large eddy over a stretch of its size; a small one mostly right at its tip, where the lift
            // falls only with the square root of the size (Sears, Amiet: noise of a leading edge in turbulence).
            press += past * bell * std::sqrt (eddy.size * meanSize) / path / (1.0f + miss * miss);
        }
        ++i;
    }
    shove /= share;  // Swirl x the time it takes to go by
    press *= rho * share * speed * speed;
}

void WhistleModel::tick (float& windowOut, float& bodyOut)
{
    if (rampRemaining > 0)
    {
        for (int i = 0; i < kNumHoles; ++i)
            current.openness[(size_t) i] += opennessStep[(size_t) i];
        current.footOpenness += footStep;
        current.mouthPressure += pressureStep;
        current.edgeShift += edgeStep;
        current.spreadingShift += spreadingStep;
        current.noiseGain += noiseGainStep;
        if (--rampRemaining == 0)
            current = target;
    }

    const auto& cfg = config;
    const int n = cfg.numSegments;
    std::array<float, kMaxSegments> arriveRight {}, arriveLeft {}, sendRight {}, sendLeft {};

    // 1. Waves arriving at the ends of each section.
    for (int k = 0; k < n; ++k)
    {
        const auto& loss = cfg.loss[(size_t) k];
        const int newest = cfg.delayNewest[(size_t) k];
        const auto& weights = cfg.delayWeights[(size_t) k];
        arriveRight[(size_t) k] = lossRight[(size_t) k].process (right[(size_t) k].read (newest, weights), loss);  // At junction k+1
        arriveLeft[(size_t) k] = lossLeft[(size_t) k].process (left[(size_t) k].read (newest, weights), loss);     // At junction k
    }

    // 2. Jet. Breath pressure gives the jet speed; the sound in the window deflects the jet, the deflection
    //    grows on the way to the edge and arrives there after the jet's travel time.
    //
    //    The breath accelerates the air in the windway (mass rho L per unit area) against the pressure it takes
    //    to leave at that speed (Bernoulli): rho L dU/dt = p - rho U^2 / 2. Time constant L / U: ~1 ms when
    //    blowing softly, ~0.3 ms when blowing hard. Solved implicitly, which is stable for any length; with
    //    no mass the speed follows the pressure at once.
    //    Viscous drag: once the breath stops, the Bernoulli term alone lets the air coast (U = U0 / (1 + U0 t / 2L):
    //    still ~1 m/s 50 ms later), and that slow jet keeps feeding the bore, so a note's end rang on as a pure
    //    tone (Q ~120 against the bore's ~70) that glided as the fingers moved. Below the speed at which the flow
    //    is fully developed over the windway (entry length 0.16 h^2 U / nu = L: ~2.6 m/s for 1 x 28 mm) the
    //    walls stop it, as plane Poiseuille flow (8 mu L / h^2 per m/s on the core speed: ~8 ms). Faster, the
    //    boundary layers are thin and the core is inviscid (the flow share below covers them), so the drag fades
    //    out as (U_fd / U)^2: a few Pa at the softest playing.
    const float pressure = std::max (0.0f, current.mouthPressure);
    const float massLength = windwayMass.load (std::memory_order_relaxed) * cfg.windwayLength;  // m
    if (massLength > 1.0e-6f)
    {
        // U' d + a U'^2 = b, with a = dt / 2L, b = U + p dt / (rho L), d = 1 + dt drag / (rho L) (drag at the
        // previous speed); root written to avoid cancellation.
        const float dt = 1.0f / (float) rate;
        const float hw = cfg.windwayHeight;
        const float developedSpeed = cfg.windwayLength * kKinematicViscosity / (0.16f * hw * hw);  // m/s
        const float relative = windwaySpeed / std::max (1.0e-3f, developedSpeed);
        const float drag = windwayFriction.load (std::memory_order_relaxed) * 8.0f * (float) kAirViscosity * cfg.windwayLength
                           / (hw * hw) / (1.0f + relative * relative);  // Pa per m/s
        const float a = dt / (2.0f * massLength);
        const float b = windwaySpeed + pressure * dt / (rho * massLength);
        const float damped = 1.0f + drag * dt / (rho * massLength);
        windwaySpeed = 2.0f * b / (damped + std::sqrt (damped * damped + 4.0f * a * b));
    }
    else
    {
        windwaySpeed = std::sqrt (2.0f * pressure / rho);
    }
    const float jetSpeed = windwaySpeed;
    const float speed = std::max (jetSpeed, 0.5f);
    const float h = cfg.windwayHeight;

    // Friction: boundary layers grow along the windway walls (laminar, Blasius: displacement thickness
    // 1.72 sqrt(nu L / U) on each wall) and carry less flow than the jet's core, at most down to fully
    // developed flow (Poiseuille, 2/3 of the core speed on average). Blowing softly loses the most.
    float flowShare = 1.0f;
    const float friction = windwayFriction.load (std::memory_order_relaxed);
    if (friction > 0.0f)
    {
        const float displacement = std::min (h / 6.0f, 1.72f * std::sqrt (kKinematicViscosity * cfg.windwayLength / speed));
        flowShare = 1.0f - friction * 2.0f * displacement / h;
    }
    const float windowVelocity = flowIntoBore / cfg.windowArea;  // Into the pipe

    // Voicing::windowStretch (a test): the jet's way to the edge, longer or shorter with breath. The pressure goes with
    // the speed squared; at most half or twice the cut length.
    const float stretch = windowStretch.load (std::memory_order_relaxed);
    float stretched = 1.0f;
    if (stretch != 0.0f)
        stretched = limit (0.5f, 2.0f, std::pow (speed / cfg.referenceJetSpeed, 2.0f * std::log2 (std::max (0.5f, 1.0f + stretch))));
    const float jetPath = cfg.windowLength * stretched;

    jetLine[(size_t) jetWrite] = windowVelocity;
    jetWrite = (jetWrite + 1) & (kJetLineSize - 1);
    const float convection = jetConvection.load (std::memory_order_relaxed);
    const float travel = limit (2.0f, (float) kJetLineSize - 4.0f, jetPath / (convection * speed) * (float) rate);
    const int whole = (int) travel;
    const float frac = travel - (float) whole;
    const float delayed = (1.0f - frac) * jetLine[(size_t) ((jetWrite - whole) & (kJetLineSize - 1))]
                          + frac * jetLine[(size_t) ((jetWrite - whole - 1) & (kJetLineSize - 1))];

    // Turbulence. One noise signal, in a band centred on a frequency that rises with the jet speed (f ~ U / h:
    // blowing harder sounds brighter), drives two things:
    //  - edge noise: a pressure fluctuation of order rho U^2 where the jet hits the edge. It enters the bore at the
    //    window like the tone does, so the bore's resonances colour it (below the playing threshold it is an airy
    //    whoosh at the fingered note); part of it also escapes straight out of the window (see radiate below).
    //  - a small wobble of the jet's deflection, which makes the tone itself slightly unsteady.
    if ((noiseFilterCountdown--) <= 0)
    {
        noiseFilterCountdown = 8;
        const float centre = limit (300.0f, 0.3f * (float) rate, noiseStrouhal.load (std::memory_order_relaxed) * speed / h);
        noiseLowA = 1.0f - std::exp (-2.0f * (float) kPi * 1.5f * centre / (float) rate);  // Lowpass above the centre (2 poles)
        noiseHighA = 1.0f - std::exp (-2.0f * (float) kPi * 0.5f * centre / (float) rate);  // Highpass an octave below
        noiseNorm = 1.0f / std::sqrt (noiseLowA / (2.0f - noiseLowA));  // Keeps the band's level independent of its centre
    }
    noiseLow0 += noiseLowA * (gauss (rng) - noiseLow0);
    noiseLow += noiseLowA * (noiseLow0 - noiseLow);
    noiseHigh += noiseHighA * (noiseLow - noiseHigh);
    const float band = (noiseLow - noiseHigh) * noiseNorm * 1.4f;  // Second pole: ~1.4x to keep the level

    const float amount = breathNoise.load (std::memory_order_relaxed) * std::max (0.0f, current.noiseGain);
    // Edge noise: of order rho U^2 (below). The edge-dipole law (U^3) let the hiss overtake the tone at the high
    // pressures of the top notes.

    // Attack chiff: a jet that has just started (its speed well above its ~20 ms average, as after a tongued
    // attack, not in a slow swell) rolls up a starting vortex and is turbulent, and until the sound in the pipe
    // steers it across the edge (the oscillation has built up) the edge hears mostly that turbulence. Only a fast
    // jet becomes turbulent: none below a Reynolds number U h / nu of 1000 (a 1 mm windway: ~200 Pa), fully above
    // 3000 (~1100 Pa), so gentle attacks start clean and hard ones chiff.
    slowJetSpeed += slowCoeff * (jetSpeed - slowJetSpeed);
    const float starting = jetSpeed > 1.0f ? std::max (0.0f, 1.0f - slowJetSpeed / jetSpeed) : 0.0f;
    const float reynolds = jetSpeed * h / kKinematicViscosity;
    const float turbulent = limit (0.0f, 1.0f, (reynolds - 1000.0f) / 2000.0f);
    const float chiff = 1.0f + attackChiff.load (std::memory_order_relaxed) * turbulent * starting * (1.0f - jetLock);

    // Edge noise as the dynamic pressure, rho U^2 (kept at its earlier level for a low note at ~400 Pa, where it was
    // rho U^2 x sqrt(U / 20 m/s)). That U^2.5 law made the second octave 4-5 dB noisier, relative to its tone, than the
    // first; recorded Golden and Lof whistles have the same noise floor in both octaves (-66 and -69 dB between the
    // harmonics at 2.5-6 kHz).
    constexpr float kEdgeNoiseAt400Pa = 1.14f;  // sqrt(25.8 / 20)
    const float louder = 1.0f + turbulentNoise.load (std::memory_order_relaxed) * turbulent;  // Voicing::turbulentNoise
    const float steadyEdgeNoise = testEdgeNoise * louder * chiff * amount * kEdgeNoise * rho * jetSpeed * jetSpeed * kEdgeNoiseAt400Pa * band;  // Pa
    const float turbulence = testJetWobble * chiff * amount * 0.15f * band;  // In jet half-widths: a slight unsteadiness, not roughness

    // A jet amplifies disturbances most around one frequency, set by its speed and thickness (Strouhal number
    // f h / U), and less above and below. Blowing harder moves that band up, which is what lets the higher
    // register take over. Band-pass (unity gain, no phase shift at the centre), retuned every few samples.
    if ((jetFilterCountdown--) <= 0)
    {
        jetFilterCountdown = 8;
        const double thinning = std::pow (std::max (0.2, (double) speed / cfg.referenceJetSpeed), (double) jetThinning.load (std::memory_order_relaxed));
        const double centre = limit (50.0, 0.4 * rate, (double) jetStrouhal.load (std::memory_order_relaxed) * speed / h * thinning);
        const double w0 = 2.0 * kPi * centre / rate;
        const double alpha = std::sin (w0) / (2.0 * jetQ.load (std::memory_order_relaxed));
        const double a0 = 1.0 + alpha;
        jetB0 = (float) (alpha / a0);
        jetA1 = (float) (-2.0 * std::cos (w0) / a0);
        jetA2 = (float) ((1.0 - alpha) / a0);
        jetHighB0 = (float) ((1.0 + std::cos (w0)) / 2.0 / a0);
        jetLowB0 = (float) ((1.0 - std::cos (w0)) / 2.0 / a0);
        jetLowB1 = (float) ((1.0 - std::cos (w0)) / a0);
        jetHighB1 = (float) (-(1.0 + std::cos (w0)) / a0);
        const float flatTop = jetFlatTop.load (std::memory_order_relaxed);
        jetHighLowA = flatTop > 0.0f ? (float) (1.0 - std::exp (-std::min (3.0, w0 * flatTop))) : 1.0f;

        // Growth exponent alpha_i W at this speed: a slower jet fits more wavelengths of the disturbance into the
        // window and amplifies it more (limited to 3x slower than the reference, below which the note hardly sounds).
        const float slow = slowJetGrowth.load (std::memory_order_relaxed);
        const float growth = cfg.jetGrowthExponent * stretched;  // In proportion to the jet's way across the window
        const float exponent = slow > 0.0f ? growth * std::pow (std::min (kMaxSlowdown, cfg.referenceJetSpeed / speed), slow)
                                           : growth;
        // A fast jet grows less at every frequency; a slow one more, but only for long waves (high resonances
        // lie above its band, where it doesn't amplify: boosting them too makes soft breath squeak).
        jetAmplification = jetGain.load (std::memory_order_relaxed) * std::exp (std::min (exponent, growth));
        jetSlowBoost = std::exp (std::max (0.0f, exponent - growth)) - 1.0f;
        const float lowReynolds = jetLowReynolds.load (std::memory_order_relaxed);
        const float reynoldsRatio = lowReynolds * kKinematicViscosity / (speed * h);  // Re_low / Re
        jetReynoldsShare = lowReynolds > 0.0f ? 1.0f / (1.0f + reynoldsRatio * reynoldsRatio * reynoldsRatio * reynoldsRatio) : 1.0f;
        jetBoostA = (float) (1.0 - std::exp (-w0));  // One-pole lowpass at the band centre
        jetRollUpDcA = (float) (1.0 - std::exp (-w0 / 8.0));  // Three octaves below the band centre
    }
    // The jet's half-width where it meets the edge: 0.4 h leaving the flue, widening across the window as it becomes
    // turbulent (plane turbulent jet: ~0.1 per unit distance).
    const float spreading = std::max (0.0f, jetSpreading.load (std::memory_order_relaxed) + current.spreadingShift);
    const float jetHalfWidth = 0.4f * h + spreading * turbulent * 0.1f * jetPath;

    // Voicing::jetRollUp: the wave grows in steps across the window and stops growing at the roll-up size. Worked in
    // metres at the edge (the linear jet's deflection is h / U x its amplification x the filtered window flow), then
    // turned back into window flow for the band-pass, so a small signal comes out exactly as without it. The window
    // flow's slow part (the jet's own steady flow into the bore, three octaves below the band) is left out: it is no
    // wave on the jet.
    float jetInput = delayed;
    const float rollUp = jetRollUp.load (std::memory_order_relaxed);
    if (rollUp > 0.0f)
    {
        jetRollUpDc += jetRollUpDcA * (delayed - jetRollUpDc);
        const float toEdge = jetReynoldsShare * jetAmplification * h / speed;  // m per m/s of window flow
        if (toEdge > 1.0e-9f)
        {
            const float size = rollUp * jetHalfWidth;
            const float step = std::pow (jetReynoldsShare * jetAmplification, 1.0f / (float) kJetRollUpSteps);
            float wave = (delayed - jetRollUpDc) * h / speed;
            for (int k = 0; k < kJetRollUpSteps; ++k)
                wave = size * std::tanh (step * wave / size);
            jetInput = wave / toEdge + jetRollUpDc;
        }
    }
    float filtered = jetInput;
    const float flatAbove = jetFlatAbove.load (std::memory_order_relaxed);
    const float flatBelow = jetFlatBelow.load (std::memory_order_relaxed);
    float lowPassed = 0.0f;
    if (flatBelow != 0.0f)
    {
        // Voicing::jetFlatBelow: a low-pass with the band-pass's poles, added below (flat gain under the centre).
        auto& st = jetLowState;
        lowPassed = jetLowB0 * (jetInput + st[1]) + jetLowB1 * st[0] - jetA1 * st[2] - jetA2 * st[3];
        st[1] = st[0];
        st[0] = jetInput;
        st[3] = st[2];
        st[2] = lowPassed;
    }
    if (flatAbove != 0.0f)
    {
        auto& st = jetHighState;
        const float y = jetHighB0 * (jetInput + st[1]) + jetHighB1 * st[0] - jetA1 * st[2] - jetA2 * st[3];
        st[1] = st[0];
        st[0] = jetInput;
        st[3] = st[2];
        st[2] = y;
    }
    for (int stage = 0; stage < jetStages.load (std::memory_order_relaxed); ++stage)
    {
        auto& st = jetState[(size_t) stage];
        const float y = jetB0 * (filtered - st[1]) - jetA1 * st[2] - jetA2 * st[3];
        st[1] = st[0];
        st[0] = filtered;
        st[3] = st[2];
        st[2] = y;
        filtered = y;
    }

    if (flatAbove != 0.0f)
    {
        // Flattened above the centre (Voicing::jetFlatAbove): the high-pass, rolled off from jetFlatTop x the centre.
        jetHighLow1 += jetHighLowA * (jetHighState[2] - jetHighLow1);
        jetHighLow2 += jetHighLowA * (jetHighLow1 - jetHighLow2);
        filtered += flatAbove * jetHighLow2;
    }
    filtered += flatBelow * lowPassed;
    // The slow jet's extra growth is for long waves (at and below the band centre), not for high resonances.
    jetBoostLow += jetBoostA * (filtered - jetBoostLow);
    float grown = jetReynoldsShare * jetAmplification * (filtered + jetSlowBoost * jetBoostLow);
    if (jetModel.load (std::memory_order_relaxed) == 1)
    {
        // The theory's jet: the window's sound over the last ~64 h / U, weighted by the jet's impulse response.
        const float spacing = std::min (cfg.jetTapStep * h / speed * (float) rate, ((float) kJetLineSize - 8.0f) / (float) Config::kJetTaps);
        float sum = 0.0f;
        for (int k = 0; k < Config::kJetTaps; ++k)
        {
            const float at = 1.0f + (float) k * spacing;
            const int tapWhole = (int) at;
            const float tapFrac = at - (float) tapWhole;
            sum += cfg.jetTaps[(size_t) k] * ((1.0f - tapFrac) * jetLine[(size_t) ((jetWrite - tapWhole) & (kJetLineSize - 1))]
                                              + tapFrac * jetLine[(size_t) ((jetWrite - tapWhole - 1) & (kJetLineSize - 1))]);
        }
        grown = jetReynoldsShare * jetGain.load (std::memory_order_relaxed) * sum;
    }
    const float pushAmount = eddyPush.load (std::memory_order_relaxed), pressAmount = eddyNoise.load (std::memory_order_relaxed);
    float shove = 0.0f, press = 0.0f;  // m, Pa
    if (pushAmount > 0.0f || pressAmount > 0.0f)
    {
        const float developed = reynolds * reynolds / (reynolds * reynolds + kEddyReynolds * kEddyReynolds);
        const float front = eddyStart.load (std::memory_order_relaxed) * starting * (1.0f - jetLock);
        followEddies (cfg, speed, (chiff * developed + front) * std::max (0.0f, current.noiseGain), jetHalfWidth, jetPath, shove, press);
    }
    const float deflection = h * grown / speed + turbulence * jetHalfWidth * std::min (1.0f, jetSpeed / 20.0f) + pushAmount * shove;
    // A steady pressure difference across the jet bends it on its way: by dp W^2 / (2 rho h U^2) at the edge (a jet
    // of thickness h accelerated sideways by dp / (rho h) for W / U), so a slow jet meets the edge further off its
    // centre line than a fast one. Below the speed the lowest note is played at, the bend stays what it is there, and
    // it levels off at the jet's half-width: a jet bent ever further as the breath falls would miss the edge, and
    // notes would need more breath to start.
    const float bendPressure = jetBend.load (std::memory_order_relaxed);
    float bend = 0.0f;  // No bend set (most presets): no tanh to work out, every sample
    if (bendPressure != 0.0f)
    {
        const float bendSpeed = std::max (speed, cfg.referenceJetSpeed);
        const float freeBend = bendPressure * jetPath * jetPath / (2.0f * rho * h * bendSpeed * bendSpeed);
        bend = jetHalfWidth * std::tanh (freeBend / jetHalfWidth);
    }
    const float edge = cfg.edgeOffset + current.edgeShift + bend;  // Where the jet's centre line meets the edge
    const float jetFlow = cfg.windowWidth * jetHalfWidth * jetSpeed * flowShare * std::tanh ((deflection - edge) / jetHalfWidth);

    // The edge turbulence comes in bursts as the jet sweeps across the edge (pulsed noise, locked to the tone),
    // which the ear hears as breathiness in the note rather than as a separate hiss. Below the playing threshold
    // the jet hardly moves off the edge, so the airy noise stays steady.
    const float acrossEdge = 1.0f / std::cosh ((deflection - edge) / jetHalfWidth);
    jetLock += lockCoeff * (std::min (1.0f, std::abs (deflection - edge) / jetHalfWidth) - jetLock);
    const float pulsing = noisePulsing.load (std::memory_order_relaxed);
    const float edgeNoise = steadyEdgeNoise * (1.0f - pulsing + pulsing * acrossEdge * acrossEdge) + pressAmount * press;
    jetFromEdge = deflection - edge;
    const float jetFlowRate = (jetFlow - lastJetFlow) * (float) rate;
    lastJetFlow = jetFlow;

    // Pressure the jet produces across the window (jet drive), minus losses from vortices shed at the edge.
    const float jetDrive = rho * cfg.dipoleLength * std::sqrt (stretched) / cfg.windowArea * jetFlowRate;
    const float vortexDrop = -vortexLoss.load (std::memory_order_relaxed) * 0.5f * rho * (windowVelocity / 0.6f) * std::abs (windowVelocity / 0.6f);
    const float source = jetDrive + vortexDrop + edgeNoise + testSource;
    if (jetLog != nullptr)
        jetLog->insert (jetLog->end(), { (deflection - edge) / jetHalfWidth, jetFlow, jetDrive, vortexDrop });

    // 3. Window end. The jet's pressure pushes the air in the window (mass M) into the bore:
    //    p_top = source - M dU/dt, with p_top = p+ + p- and U = (p+ - p-) / Z0, solved for the outgoing p+
    //    with the trapezoidal rule.
    const float arrivingTop = arriveLeft[0];
    //    The radiating outer part adds p_rad = b0 U[n] + w (w from the previous sample) to the window's pressure drop.
    const bool windowRadiates = testWindowLoss;
    const float m = windowRadiates ? cfg.windowMass : cfg.windowMassFull, z0 = cfg.boreImpedance;
    const float b0 = windowRadiates ? cfg.windowRadB0 : 0.0f;
    const float radiationShare = b0 / z0;
    const float radiationState = -b0 * flowIntoBore - cfg.windowRadA1 * windowRadPressure;
    const float outgoing = (source + lastSource - topPressure - (1.0f - m) * arrivingTop + m * z0 * flowIntoBore
                            - (windowRadiates ? radiationState + windowRadPressure : 0.0f) + radiationShare * arrivingTop)
                           / (1.0f + m + radiationShare);
    sendRight[0] = outgoing;
    topPressure = outgoing + arrivingTop;
    lastSource = source;
    flowIntoBore = (outgoing - arrivingTop) / z0;
    windowRadPressure = windowRadiates ? b0 * flowIntoBore + radiationState : 0.0f;
    if (windowFlowLog != nullptr)
        windowFlowLog->push_back (flowIntoBore);

    auto radiate = [&] (int junction, float flow)  // Junction 0 is the window; the others the holes and the foot.
    {
        auto& buffer = radiation[junction == 0 ? 0 : 1];
        const float d = cfg.radiationDelay[(size_t) junction];
        const int i = (int) d;
        const float f = d - (float) i;
        buffer[(size_t) ((radiationRead + i) & (kRadiationSize - 1))] += flow * (1.0f - f);
        buffer[(size_t) ((radiationRead + i + 1) & (kRadiationSize - 1))] += flow * f;
    };
    // Out of the window: the air the bore pushes out, plus the edge noise that escapes directly.
    radiate (0, testWindowRadiation * -flowIntoBore + directNoise.load (std::memory_order_relaxed) * kDirectNoise * edgeNoise * cfg.windowArea / (rho * c));

    // 4. Junctions inside the bore. Pressure there is the area-weighted sum of the arriving waves, filtered by
    //    the hole's shunt: its open part is a short tube to the outside that lets low frequencies escape (an
    //    inertance, and radiating: the outer part of its air mass in parallel with the resistance rho c / A, which
    //    takes energy out as Acoustics' radiation resistance does), its covered part a small closed chimney whose
    //    air volume flattens the notes below it (a compliance). With G = (S1 + S2) / (rho c) the bore's
    //    admittance at the junction and Y the hole's, p = sum G / (G + Y): third order in s, bilinear transform
    //    per sample (openness changes). The open branch's own flow is what radiates.
    const double motionLoss = limit (0.0f, 2.0f, fingerMotionDamping.load (std::memory_order_relaxed));
    const double bilinearK = 2.0 * rate;
    auto bilinear = [bilinearK] (double c0, double c1, double c2, double c3, double* out)  // c0 + c1 s + c2 s^2 + c3 s^3
    {
        const double k = bilinearK, a0 = c0, a1 = c1 * k, a2 = c2 * k * k, a3 = c3 * k * k * k;
        out[0] = a0 + a1 + a2 + a3;
        out[1] = 3.0 * a0 + a1 - a2 - 3.0 * a3;
        out[2] = 3.0 * a0 - a1 - a2 + 3.0 * a3;
        out[3] = a0 - a1 + a2 - a3;
    };
    std::array<float, kMaxSegments + 1> junctionPressure {};
    junctionPressure[0] = topPressure;
    for (int jn = 1; jn < n; ++jn)
    {
        const float a = arriveRight[(size_t) jn - 1], b = arriveLeft[(size_t) jn];
        const float s1 = cfg.area[(size_t) jn - 1], s2 = cfg.area[(size_t) jn];
        const float sum = 2.0f * (s1 * a + s2 * b) / (s1 + s2);
        float p = sum;

        const int hole = cfg.holeAt[(size_t) jn];
        if (hole >= 0)
        {
            const double open = limit (0.0, 1.0, (double) current.openness[(size_t) hole]);
            const double gapDamping = fingerGapDamping.load (std::memory_order_relaxed);
            auto& filter = holeFilters[(size_t) jn];
            // A rapidly changing gap sheds energy while the bore retunes. Approximate this
            // unresolved loss with a series resistance in the hole, separate from steady
            // viscous drag. Use actual aperture travel per second (including control ramps).
            // A full stroke in 15 ms saturates the estimate. Smooth over ~1 ms so sensor
            // frame boundaries don't step the resistance. Both times are empirical.
            const double apertureChange = filter.open < 0.0 ? 0.0 : std::abs (open - filter.open);
            const double speedFraction = std::min (1.0, apertureChange * rate * 0.015);
            double motion = filter.open < 0.0 ? 0.0 : filter.motion;
            motion += (motionLoss * speedFraction - motion) * (1000.0 / rate);
            if (motion < 1.0e-5 && speedFraction == 0.0)
                motion = 0.0;
            if (! exactlyEqual (motion, filter.motion) || ! exactlyEqual (open, filter.open) || ! exactlyEqual (gapDamping, filter.gapDamping))
            {
                filter.motion = motion;
                const double mi = cfg.holeInnerMass[(size_t) hole], mr = cfg.holeOuterMass[(size_t) hole];
                const double r = cfg.holeRadiationResistance[(size_t) hole];
                // A fully open hole keeps a trace of compliance: avoids a pole-zero pair exactly at the Nyquist frequency.
                const double compliance = cfg.holeCompliance[(size_t) hole] * std::max (1.0 - open, 0.02);
                const double gjNow = (s1 + s2) / (rho * c);

                // A partly open hole lets air out through the thin gap under the finger: a viscous resistance rv in
                // series with the open part, huge when the gap is a fraction of a millimetre (it damps the resonance of
                // the hole's air mass with the trapped chimney air, which otherwise "plops" as a finger lifts),
                // negligible once the hole is more than about a quarter open. Scaled by the openness like the rest of
                // the open branch (orv).
                double orv = 0.0;
                if (open > 0.0 && open < 1.0 && gapDamping > 0.0)
                {
                    const double gap = cfg.holeGapHeight[(size_t) hole] / (1.0 / open - 1.0);
                    orv = std::min (1.0e15, gapDamping * open * cfg.holeGapViscous[(size_t) hole] / (gap * gap * gap));
                }

                // Scale by the hole impedance and taper away as the finger clears the rim.
                // This is the scaled resistance (open * R). A sealed hole has zero flow.
                orv += r * motion * (1.0 - open) * (1.0 - open);

                // Open branch Y_o = open (r + s mr) / (mi mr s^2 + ((mi + mr) r + orv mr) s + orv r), covered part s C.
                // p / sum = G Do / D, open-branch flow / sum = G open (r + s mr) / D, with Do the open branch's
                // denominator above and D = (G + s C) Do + open (r + s mr).
                const double d0 = orv * r, d1 = (mi + mr) * r + orv * mr, d2 = mi * mr;
                bilinear (gjNow * d0, gjNow * d1, gjNow * d2, 0.0, filter.num);
                bilinear (gjNow * open * r, gjNow * open * mr, 0.0, 0.0, filter.flowNum);
                bilinear (gjNow * d0 + open * r, gjNow * d1 + compliance * d0 + open * mr, gjNow * d2 + compliance * d1, compliance * d2, filter.den);
                filter.open = open;
                filter.gapDamping = gapDamping;
                filter.gj = gjNow;
            }
            const double gj = filter.gj;
            const double* num = filter.num;
            const double* flowNum = filter.flowNum;
            const double* den = filter.den;

            auto& st = holeState[(size_t) jn];  // sum x1 x2 x3, p y1 y2 y3, flow f1 f2 f3
            // A finger landing pushes air in: a flow into the junction, which the hole's own admittance lets
            // escape while it is still open and which goes into the bore once it is shut.
            const double x0 = sum + fingerTap.load (std::memory_order_relaxed) * tapPeakFlow[(size_t) hole] * tapShape ((size_t) hole) / gj;
            const double pNew = (num[0] * x0 + num[1] * st[0] + num[2] * st[1] + num[3] * st[2]
                                 - den[1] * st[3] - den[2] * st[4] - den[3] * st[5]) / den[0];
            const double flow = (flowNum[0] * x0 + flowNum[1] * st[0] + flowNum[2] * st[1] + flowNum[3] * st[2]
                                 - den[1] * st[6] - den[2] * st[7] - den[3] * st[8]) / den[0];
            st = { x0, st[0], st[1], pNew, st[3], st[4], flow, st[6], st[7] };
            p = (float) pNew;

            radiate (jn, testBodyRadiation * (float) flow);
        }

        sendRight[(size_t) jn] = p - b;
        sendLeft[(size_t) jn - 1] = p - a;
        junctionPressure[(size_t) jn] = p;
    }

    // 5. Foot: open (radiating, reflection -1 at low frequencies) or, if the bell sensor may close it, a blend
    //    towards a closed end (reflection +1, nothing radiated).
    const float arrivingFoot = arriveRight[(size_t) n - 1];
    const float lowpassed = cfg.footB * (arrivingFoot + footX1) + cfg.footA * footY1;
    footX1 = arrivingFoot;
    footY1 = lowpassed;
    const float footOpen = cfg.bellClosesFoot ? limit (0.0f, 1.0f, current.footOpenness) : 1.0f;
    const float reflectedFoot = -footOpen * lowpassed + (1.0f - footOpen) * arrivingFoot;
    sendLeft[(size_t) n - 1] = reflectedFoot;
    junctionPressure[(size_t) n] = arrivingFoot + reflectedFoot;
    radiate (n, testBodyRadiation * cfg.area[(size_t) n - 1] / (rho * c) * (arrivingFoot - reflectedFoot));

    // 6. Send the new waves into the sections.
    for (int k = 0; k < n; ++k)
    {
        right[(size_t) k].push (sendRight[(size_t) k]);
        left[(size_t) k].push (sendLeft[(size_t) k]);
    }

    // Radiated sound: pressure at the listener is proportional to the rate of change of the radiated flow.
    float out[2];
    for (size_t part = 0; part < 2; ++part)  // Window, then holes and foot
    {
        const float radiated = radiation[part][(size_t) radiationRead];
        radiation[part][(size_t) radiationRead] = 0.0f;
        out[part] = rho / (4.0f * (float) kPi * (float) kListenerDistance) * (radiated - lastRadiatedFlow[part]) * (float) rate;
        lastRadiatedFlow[part] = radiated;
    }
    radiationRead = (radiationRead + 1) & (kRadiationSize - 1);
    // The impact also rings the instrument's body, heard straight from it. 0.033 Pa at the listener per m/s: a tap at
    // an everyday 0.3 m/s is about -46 dBFS at Body knock 1.
    {
        const float pitch = bodyPitch.load (std::memory_order_relaxed), ring = bodyRing.load (std::memory_order_relaxed);
        if (! exactlyEqual (pitch, bodyCoeffPitch) || ! exactlyEqual (ring, bodyCoeffRing))
        {
            bodyCoeffPitch = pitch;
            bodyCoeffRing = ring;
            constexpr std::array<float, kBodyModes> ratio { 1.0f, 2.3f, 3.9f }, damping { 1.0f, 0.8f, 0.6f }, strength { 1.0f, 0.6f, 0.35f };
            for (size_t bodyMode = 0; bodyMode < kBodyModes; ++bodyMode)
            {
                const float w = std::min (3.0f, 2.0f * (float) kPi * pitch * ratio[bodyMode] / (float) rate);
                const float q = std::max (1.0f, ring * damping[bodyMode]);
                const float pole = std::exp (-0.5f * w / q);
                // With the impact normalised to unit area below, a push much shorter than a period rings at its peak height.
                bodyCoeffs[bodyMode] = { strength[bodyMode] * std::sin (w), 2.0f * pole * std::cos (w), -pole * pole };
            }
        }
        float impact = 0.0f;
        for (size_t fingerHole = 0; fingerHole < kNumHoles; ++fingerHole)
            if (tapPosition[fingerHole] < tapRise[fingerHole] + tapFall[fingerHole])
            {
                // The air is pushed gradually, but the body is struck only when the fingertip stops against the
                // rim: a short bump (a quarter of the rise) at the end of the approach, of unit area.
                const int intoImpact = tapPosition[fingerHole] - tapRise[fingerHole], impactLength = std::max (2, tapRise[fingerHole] / 4);
                if (intoImpact >= 0 && intoImpact < impactLength)
                {
                    const float bump = std::sin ((float) kPi * ((float) intoImpact + 0.5f) / (float) impactLength);
                    impact += tapSpeed[fingerHole] * bump * bump * 2.0f / (float) impactLength;
                }
                ++tapPosition[fingerHole];
            }
        impact *= bodyKnock.load (std::memory_order_relaxed) * 0.033f;
        for (size_t bodyMode = 0; bodyMode < kBodyModes; ++bodyMode)
        {
            auto& mode = bodyState[bodyMode];
            const auto& k = bodyCoeffs[bodyMode];
            const float ringing = k[0] * impact + k[1] * mode[0] + k[2] * mode[1];
            mode[1] = mode[0];
            mode[0] = ringing;
            out[1] += ringing;
        }
    }

    windowOut = out[0];
    bodyOut = out[1];

    if (scope.enabled.load (std::memory_order_relaxed))
    {
        const int w = scope.written.load (std::memory_order_relaxed);
        const auto i = (size_t) (w & (Scope::size - 1));
        scope.deflection[i].store (deflection, std::memory_order_relaxed);
        scope.jetFlow[i].store (jetFlow, std::memory_order_relaxed);
        scope.windowFlow[i].store (flowIntoBore, std::memory_order_relaxed);
        scope.drive[i].store (jetDrive, std::memory_order_relaxed);
        scope.vortex[i].store (vortexDrop, std::memory_order_relaxed);
        scope.sound[i].store (out[0] + out[1], std::memory_order_relaxed);
        scope.written.store (w + 1, std::memory_order_release);

        constexpr float smoothing = 0.002f;  // ~5 ms at 96 kHz
        for (int j = 0; j <= n; ++j)
        {
            const float p = junctionPressure[(size_t) j];
            junctionPower[(size_t) j] += smoothing * (p * p - junctionPower[(size_t) j]);
            junctionCorrelation[(size_t) j] += smoothing * (p * topPressure - junctionCorrelation[(size_t) j]);
        }
        if ((scopeCountdown--) <= 0)
        {
            scopeCountdown = 64;
            scope.rate.store ((float) rate, std::memory_order_relaxed);
            scope.mouthPressure.store (pressure, std::memory_order_relaxed);
            scope.jetSpeed.store (jetSpeed, std::memory_order_relaxed);
            scope.flowShare.store (flowShare, std::memory_order_relaxed);
            scope.travelSamples.store (travel, std::memory_order_relaxed);
            scope.growthExponent.store (std::log (jetAmplification / std::max (0.01f, jetGain.load (std::memory_order_relaxed))),
                                        std::memory_order_relaxed);
            scope.bandCentre.store (jetStrouhal.load (std::memory_order_relaxed) * speed / h, std::memory_order_relaxed);
            scope.slowBoost.store (jetSlowBoost, std::memory_order_relaxed);
            scope.edge.store (edge, std::memory_order_relaxed);
            scope.halfWidth.store (jetHalfWidth, std::memory_order_relaxed);
            const int count = std::min (n + 1, Scope::maxJunctions);
            for (int j = 0; j < count; ++j)
            {
                scope.junctionX[(size_t) j].store (cfg.junctionX[(size_t) j], std::memory_order_relaxed);
                scope.junctionRms[(size_t) j].store (std::sqrt (junctionPower[(size_t) j]), std::memory_order_relaxed);
                scope.junctionSign[(size_t) j].store (junctionCorrelation[(size_t) j] >= 0.0f ? 1.0f : -1.0f, std::memory_order_relaxed);
            }
            scope.junctions.store (count, std::memory_order_relaxed);
        }
    }

    jetVelocity.store (jetSpeed, std::memory_order_relaxed);
}

void WhistleModel::render (float* out, int numSamples)
{
    render (out, out, numSamples);
}

void WhistleModel::render (float* windowOut, float* bodyOut, int numSamples)
{
    if (hasPending.load())
    {
        const SpinLock::ScopedTryLock lock (pendingLock);
        if (lock.isLocked())
        {
            const bool sameShape = pending.numSegments == config.numSegments;
            config = pending;
            hasPending = false;
            for (auto& filter : holeFilters)
                filter.open = -1.0;  // Made for the old geometry
            if (! sameShape)  // Different sections: start the bore from rest.
            {
                for (auto& d : right) d = {};
                for (auto& d : left) d = {};
                for (auto& st : holeState)
                    st.fill (0.0f);
            }
        }
    }

    // 1.0 in the output is 2 Pa at the listener (100 dB SPL).
    const float gain = std::pow (10.0f, outputGainDb.load() / 20.0f) * 0.5f;

    for (int i = 0; i < numSamples; ++i)
    {
        for (int phase = 0; phase < oversampling; ++phase)
        {
            // DC blocker on the internal-rate signals, then into the decimation filters.
            float x[2];
            tick (x[0], x[1]);
            for (size_t source = 0; source < 2; ++source)
            {
                const float y = x[source] - dcX1[source] + 0.9995f * dcY1[source];
                dcX1[source] = x[source];
                dcY1[source] = y;
                decimatorBuffer[source][(size_t) decimatorWrite] = y;
            }
            decimatorWrite = (decimatorWrite + 1) % kDecimatorTaps;
        }

        float sample[2] = { 0.0f, 0.0f };
        if (oversampling == 1)
        {
            // No decimation: the newest samples (the filter's delay doesn't matter, so take them at once).
            const auto newest = (size_t) ((decimatorWrite + kDecimatorTaps - 1) % kDecimatorTaps);
            sample[0] = decimatorBuffer[0][newest];
            sample[1] = decimatorBuffer[1][newest];
        }
        else
        {
            for (int t = 0; t < kDecimatorTaps; ++t)
            {
                const auto at = (size_t) ((decimatorWrite + t) % kDecimatorTaps);
                sample[0] += decimatorCoeffs[(size_t) t] * decimatorBuffer[0][at];
                sample[1] += decimatorCoeffs[(size_t) t] * decimatorBuffer[1][at];
            }
        }

        sample[0] *= gain;
        sample[1] *= gain;
        if (! std::isfinite (sample[0] + sample[1]))  // Extreme settings can make the simulation unstable: start again from rest.
        {
            resetState();
            instabilityResets.fetch_add (1, std::memory_order_relaxed);
            sample[0] = sample[1] = 0.0f;
        }
        const float sum = sample[0] + sample[1];
        levelState += 0.001f * (sum * sum - levelState);
        windowOut[i] += sample[0];
        bodyOut[i] += sample[1];
    }

    level.store (std::sqrt (levelState), std::memory_order_relaxed);
}

} // namespace whistle
