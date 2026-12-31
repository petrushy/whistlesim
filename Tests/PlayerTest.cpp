// What plays, without JUCE (Source/Player), driven as an app drives it: the simulated WARBL into the stream core,
// the player rendering blocks against the same clock. Checks that it plays and stays under the limiter's ceiling,
// rests when the stream stops, plays low D from the screen, and plans and plays the test scale.

#include "Player/Player.h"
#include "Player/Recorder.h"
#include "Player/SensorSettings.h"
#include "Whistle/PlayedTuning.h"
#include "Whistle/PitchDetect.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <memory>
#include <set>
#include <thread>
#include <vector>

static int failures = 0;

static void check (bool condition, const char* what, double value)
{
    std::printf ("%s %s (%g)\n", condition ? "  ok    " : "  FAILED", what, value);
    if (! condition)
        ++failures;
}

namespace
{
constexpr double kRate = 48000.0;
constexpr int kBlock = 128;

struct Rig
{
    StreamCore stream;
    Player player { stream.audioQueue };
    double nowMs = 0.0, nextTickMs = 0.0;
    std::vector<float> left, right;  // Everything rendered

    Rig()
    {
        stream.onInfoReceived = [this] (const warbl::DeviceInfo& info) { player.setCalibration (info); };
        player.prepare (kRate, kBlock);
    }

    // Renders `seconds`, the simulator ticking every 2 ms of the same clock (as the app's timer would).
    void run (double seconds)
    {
        std::vector<float> l (kBlock), r (kBlock);
        for (int b = 0; b < (int) (seconds * kRate / kBlock); ++b)
        {
            const double blockMs = kBlock * 1000.0 / kRate;
            for (; nextTickMs < nowMs + blockMs; nextTickMs += 2.0)
                stream.simulatorTick (nextTickMs);
            player.process (l.data(), r.data(), kBlock, nowMs);
            left.insert (left.end(), l.begin(), l.end());
            right.insert (right.end(), r.begin(), r.end());
            nowMs += blockMs;
        }
    }

    double rms (double fromSeconds, double toSeconds) const
    {
        double sum = 0.0;
        const auto from = (size_t) (fromSeconds * kRate), to = std::min (left.size(), (size_t) (toSeconds * kRate));
        for (size_t i = from; i < to; ++i)
            sum += 0.5 * ((double) left[i] * left[i] + (double) right[i] * right[i]);
        return std::sqrt (sum / (double) std::max<size_t> (1, to - from));
    }

    float peak() const
    {
        float p = 0.0f;
        for (size_t i = 0; i < left.size(); ++i)
            p = std::max ({ p, std::abs (left[i]), std::abs (right[i]) });
        return p;
    }
};
} // namespace

int main()
{
    // Release and lift all six fingers together. The old bore swept up in pitch
    // and actually got louder during the first 10 ms of the falling breath.
    for (const int rate : { 44100, 48000, 96000 })
    {
        auto model = std::make_unique<whistle::WhistleModel>();
        model->prepare (rate);
        whistle::Controls controls;
        controls.mouthPressure = 700.0f;
        model->setControls (controls);
        const int held = rate * 300 / 1000, window = rate / 100;
        std::vector<float> audio ((size_t) (held + 2 * window));
        model->render (audio.data(), held);
        controls.mouthPressure = 0.0f;
        controls.openness.fill (1.0f);
        model->setControls (controls, 0.015);
        model->render (audio.data() + held, 2 * window);

        auto power = [&] (int start)
        {
            double energy = 0.0;
            for (int i = start; i < start + window; ++i)
            {
                const double sample = audio[(size_t) i];
                energy += sample * sample;
            }
            return energy / window;
        };
        const double before = power (held - window);
        check (before > 1.0e-8, "audible before finger lift", before);
        const double ratio = power (held + window) / std::max (before, 1.0e-12);
        check (ratio < 0.1, "at least 10 dB down 10-20 ms into finger lift", ratio);
        check (model->instabilityResets.load() == 0, "stable during release", rate);
    }

    std::printf ("Simulated WARBL through the stream and the player:\n");
    {
        auto rigOnHeap = std::make_unique<Rig>();  // ~1 MB: more than a Windows thread's stack
        auto& rig = *rigOnHeap;
        rig.player.whistleModel.setGeometry (whistle::presets().front());
        rig.player.whistleModel.setVoicing (whistle::presetVoicing (0));
        rig.stream.setSimulating (true);
        rig.run (6.0);
        const auto stats = rig.stream.getStats();
        check (stats.frames > 2900 && stats.lostFrames == 0, "frames arrive every 2 ms, none lost", (double) stats.frames);
        check (rig.player.blocksProcessed.load() > 2000, "blocks processed", (double) rig.player.blocksProcessed.load());
        check (rig.rms (0.2, 1.0) > 0.01, "it plays (rms in the first note)", rig.rms (0.2, 1.0));
        check (rig.peak() <= 0.891f, "the limiter keeps it under -1 dBFS", rig.peak());
        check (rig.player.measuredPressure.load() >= 0.0f && rig.player.measuredCoverage[1].load() > -0.5f, "sensor readings shown", rig.player.measuredPressure.load());

        rig.stream.setSimulating (false);
        rig.run (3.0);
        check (rig.rms (8.0, 9.0) < 1.0e-5, "silent once the stream stops", rig.rms (8.0, 9.0));
        check (rig.player.resting.load(), "resting (model and room skipped)", rig.player.resting.load() ? 1.0 : 0.0);
    }

    std::printf ("Played from the screen, all holes closed (the reverb off):\n");
    {
        auto rigOnHeap = std::make_unique<Rig>();  // ~1 MB: more than a Windows thread's stack
        auto& rig = *rigOnHeap;
        rig.player.reverb.wetDb = -100.0f;
        rig.player.whistleModel.setGeometry (whistle::presets().front());
        rig.player.whistleModel.setVoicing (whistle::presetVoicing (0));
        for (auto& o : rig.player.manualOpenness)
            o = 0.0f;
        rig.player.manualPressure = 350.0f;
        rig.player.manualPlay = true;
        rig.run (1.5);
        std::vector<float> steady (rig.left.begin() + (long) (0.8 * kRate), rig.left.begin() + (long) (1.4 * kRate));
        double clarity = 0.0;
        const double hz = whistle::measurePitch (steady, kRate, clarity);
        const double cents = 1200.0 * std::log2 (hz / 587.33);
        check (std::abs (cents) < 50.0, "plays D5 (cents from 587.33 Hz)", cents);
    }

    std::printf ("Test scale:\n");
    {
        auto rigOnHeap = std::make_unique<Rig>();  // ~1 MB: more than a Windows thread's stack
        auto& rig = *rigOnHeap;
        const auto& g = whistle::presets().front();
        rig.player.whistleModel.setGeometry (g);
        rig.player.whistleModel.setVoicing (whistle::presetVoicing (0));
        rig.player.setScaleInstrument (g, 587.33);
        rig.player.playScale();
        for (int wait = 0; wait < 600 && ! rig.player.isScaleActive(); ++wait)
            std::this_thread::sleep_for (std::chrono::milliseconds (10));
        for (int wait = 0; wait < 6000 && rig.player.getScaleStatus().rfind ("Scale:", 0) != 0; ++wait)
        {
            rig.run (0.01);  // The audio keeps running while it plans
            std::this_thread::sleep_for (std::chrono::milliseconds (5));
        }
        const auto status = rig.player.getScaleStatus();
        check (status.rfind ("Scale:", 0) == 0, ("plays: \"" + status + "\"").c_str(), 0.0);
        const size_t before = rig.left.size();
        rig.run (2.0);
        check (rig.rms ((double) before / kRate + 0.5, (double) before / kRate + 2.0) > 0.01, "the scale sounds", rig.rms ((double) before / kRate + 0.5, (double) before / kRate + 2.0));
        rig.player.playScale();  // Stops it
        check (! rig.player.isScaleActive(), "stops", 0.0);
    }

    std::printf ("Recording (the simulated WARBL, 2 s):\n");
    {
        auto rigOnHeap = std::make_unique<Rig>();
        auto& rig = *rigOnHeap;
        rig.stream.setSimulating (true);
        Recorder recorder;
        const auto folder = std::filesystem::temp_directory_path() / "whistlesim-player-test";
        std::error_code ignored;
        std::filesystem::remove_all (folder, ignored);
        const bool started = recorder.start (folder.string(), kRate, { "WhistleSim recording " + Recorder::isoTime(), "sensors " + sensorsToText (rig.player) });
        check (started, "the files open", 0.0);
        // As the apps do: the audio from the audio callback, the frames from the UI queue.
        std::vector<float> l (kBlock), r (kBlock);
        for (int b = 0; b < (int) (2.0 * kRate / kBlock); ++b)
        {
            for (; rig.nextTickMs < rig.nowMs + kBlock * 1000.0 / kRate; rig.nextTickMs += 2.0)
                rig.stream.simulatorTick (rig.nextTickMs);
            rig.player.process (l.data(), r.data(), kBlock, rig.nowMs);
            const float* channels[2] = { l.data(), r.data() };
            recorder.addAudio (channels, 2, kBlock, rig.nowMs);
            ReceivedFrame frame;
            while (rig.stream.uiQueue.pop (frame))
                recorder.addFrame (frame);
            rig.nowMs += kBlock * 1000.0 / kRate;
        }
        recorder.stop();

        const auto base = folder / recorder.getBaseName();
        std::ifstream wav (std::filesystem::path (base).concat (".wav"), std::ios::binary);
        char head[44] = {};
        wav.read (head, 44);
        const auto dataBytes = (uint32_t) (uint8_t) head[40] | (uint32_t) (uint8_t) head[41] << 8 | (uint32_t) (uint8_t) head[42] << 16 | (uint32_t) (uint8_t) head[43] << 24;
        const auto fileBytes = std::filesystem::file_size (std::filesystem::path (base).concat (".wav"));
        const double seconds = dataBytes / 6.0 / kRate;
        check (std::string (head, 4) == "RIFF" && std::string (head + 8, 8) == "WAVEfmt " && dataBytes + 44 == fileBytes, "the WAV's header and size agree", (double) fileBytes);
        check (std::abs (seconds - 2.0) < 0.01, "2 s of audio", seconds);

        std::ifstream csv (std::filesystem::path (base).concat (".csv"));
        std::string line;
        int rows = 0, comments = 0;
        bool sensorsLine = false, audioStart = false;
        while (std::getline (csv, line))
        {
            if (line.rfind ("# ", 0) == 0)
            {
                ++comments;
                sensorsLine = sensorsLine || line.rfind ("# sensors {", 0) == 0;
                audioStart = audioStart || line.rfind ("# audio started at arrival_ms ", 0) == 0;
            }
            else if (line.rfind ("device_ms", 0) != 0)
                ++rows;
        }
        wav.close();
        csv.close();  // Before removing the folder: Windows won't delete open files
        check (rows > 950 && rows < 1050, "a CSV row per frame (500 a second)", rows);
        check (sensorsLine && audioStart, "the header's sensor settings and the audio's start", comments);

        // Quick takes (several in one second) each keep their own files.
        std::set<std::string> names { recorder.getBaseName() };
        for (int take = 0; take < 3; ++take)
        {
            recorder.start (folder.string(), kRate, { "take " + std::to_string (take) });
            names.insert (recorder.getBaseName());
            recorder.stop();
        }
        int files = 0;
        for (const auto& entry : std::filesystem::directory_iterator (folder, ignored))
            files += entry.path().extension() == ".wav" || entry.path().extension() == ".csv";
        check (names.size() == 4 && files == 8, "quick takes don't replace each other (files kept)", files);

        // The sensor settings survive a round trip as text.
        auto other = std::make_unique<Rig>();
        rig.player.breathCurve = 51.0f;
        rig.player.tiltEnabled = true;
        check (sensorsFromText (sensorsToText (rig.player), other->player) && other->player.breathCurve.load() == 51.0f && other->player.tiltEnabled.load(),
               "sensor settings as text, and back", other->player.breathCurve.load());
        std::filesystem::remove_all (folder, ignored);
    }

    std::printf ("Smoothing the learned breath:\n");
    {
        // Learned breaths along p = 300 (f / f0)^1.8 with +-10 % scatter, on every second fingering of the chart.
        auto g = whistle::presets().front();
        const auto& chart = whistle::chartFor (g.chart);
        for (size_t i = 0; i < chart.size(); i += 2)
            g.tuning.learnedBreath[whistle::fingeringId (chart[i])] = 300.0 * std::pow (2.0, 1.8 * chart[i].semitones / 12.0) * (i % 4 == 0 ? 1.1 : 0.9);
        const auto fit = whistle::smoothLearnedBreath (g);
        check (fit.has_value() && std::abs (fit->exponent - 1.8) < 0.1, "the exponent found (1.8)", fit ? fit->exponent : 0.0);
        check (fit.has_value() && std::abs (fit->spreadPercent - 10.0) < 2.0, "the scatter found (10 %)", fit ? fit->spreadPercent : 0.0);
        double worst = 0.0;
        for (size_t i = 0; i < chart.size(); i += 2)
        {
            const double value = g.tuning.learnedBreath[whistle::fingeringId (chart[i])];
            worst = std::max (worst, std::abs (value / (300.0 * std::pow (2.0, 1.8 * chart[i].semitones / 12.0)) - 1.0));
        }
        check (worst < 0.05, "the values on the curve (within 5 %)", worst);
        auto few = whistle::presets().front();
        few.tuning.learnedBreath[whistle::fingeringId (chart[0])] = 300.0;
        check (! whistle::smoothLearnedBreath (few).has_value(), "fewer than three pitches: left alone", 0.0);
    }

    std::printf ("Bluetooth batches: the time between them on WARBL's clock:\n");
    {
        auto stream = std::make_unique<StreamCore>();  // The queues: too big for a Windows thread's stack
        stream->simulateBluetooth = true;
        stream->setSimulating (true);
        for (int tick = 0; tick < 1500; ++tick)  // 3 s of the 2 ms timer: 5 samples every 15 ms
            stream->simulatorTick (tick * 2.0);
        const auto stats = stream->getStats();
        check (stats.bluetooth && std::abs (stats.batchIntervalMs - 15.0) < 0.5, "a batch every 15 ms", stats.batchIntervalMs);
        check (std::abs (stats.framesPerBatch - 5.0) < 0.2, "5 samples each", stats.framesPerBatch);
        const auto summary = StreamCore::transportSummary (stats, true);
        check (summary.rfind ("Bluetooth: a batch every 15.0 ms", 0) == 0, ("summary: \"" + summary + "\"").c_str(), 0.0);
        check (StreamCore::transportSummary (stats, false).empty(), "nothing when no frames arrive", 0.0);
    }

    std::printf ("Slow Bluetooth: arrival jitter past 10 ms is measured, not cut off:\n");
    {
        auto stream = std::make_unique<StreamCore>();
        stream->simulateBluetooth = true;
        stream->setSimulating (true);
        for (int tick = 0; tick < 5000; ++tick)  // 10 s, delivered only every 60 ms
            stream->simulatorTick (std::ceil (tick * 2.0 / 60.0) * 60.0);
        const auto stats = stream->getStats();
        const double p50 = stats.jitterPercentileMs (0.5), p999 = stats.jitterPercentileMs (0.999);
        check (p50 > 20.0 && p50 < 40.0, "half the frames within about half the 60 ms", p50);
        check (p999 > 50.0 && p999 < 75.0, "the slowest about 60 ms late", p999);
    }

    std::printf (failures == 0 ? "All player tests passed\n" : "%d failures\n", failures);
    return failures == 0 ? 0 : 1;
}
