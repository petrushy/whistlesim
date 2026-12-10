// The presets' charts and keys, the L1-R3 / L2-R4 copies, and the tuning slide. Whether they play in tune is
// PlayedTuningTest's (it plays the model).

#include "Whistle/Acoustics.h"

#include <cmath>
#include <cstdio>

using namespace whistle;

int main()
{
    int failures = 0;

    // Choosing the recorder chart for a six-hole whistle opens the thumb hole and the missing front hole, below the
    // window and inside the bore; choosing the whistle chart again plugs the thumb and leaves six front holes.
    for (const auto& preset : presets())
    {
        if (preset.chart != FingeringChart::whistle)
            continue;
        auto g = preset;
        setChart (g, FingeringChart::baroqueRecorder);
        bool ok = true;
        for (const auto& h : g.holes)
            ok = ok && h.enabled && h.position > 0.0 && h.position < g.boreLength && h.diameter > 0.001;
        setChart (g, FingeringChart::whistle);
        int front = 0;
        for (int i = 1; i < kNumHoles; ++i)
            front += g.holes[(size_t) i].enabled ? 1 : 0;
        if (! ok || g.holes[0].enabled || front != 6)
        {
            std::printf ("FAILED %s: switching to the recorder chart and back gave the wrong holes\n", preset.name.c_str());
            ++failures;
        }
    }

    bool foundAlto = false, foundTenor = false;
    for (const auto& g : presets())
    {
        const double lowest = presetLowestNote (g);
        const bool alto = g.name.starts_with ("Alto recorder"), tenor = g.name.starts_with ("Tenor recorder");
        foundAlto = foundAlto || alto;
        foundTenor = foundTenor || tenor;
        if ((alto || tenor) && (g.chart != FingeringChart::baroqueRecorder || ! g.bellClosesFoot
                               || std::abs (lowest - (alto ? 349.228 : 261.626)) > 0.01))
        {
            std::printf ("FAILED recorder key/chart: %s, %.2f Hz\n", g.name.c_str(), lowest);
            ++failures;
        }
    }
    if (! foundAlto || ! foundTenor)
    {
        std::printf ("FAILED missing alto or tenor recorder preset\n");
        ++failures;
    }
    // A whistle moved from WARBL's L1-R3 sensors to L2-R4 is the same instrument: identical predicted tuning.
    for (const auto& preset : presets())
    {
        if (preset.chart == FingeringChart::baroqueRecorder)
            continue;
        auto moved = preset;
        if (! moveFrontHoles (moved, 2) || firstFrontHole (moved) != 2 || moved.holes[1].enabled || ! moved.holes[7].enabled)
        {
            std::printf ("FAILED moving %s to L2-R4\n", preset.name.c_str());
            ++failures;
            continue;
        }
        for (const auto& c : chartFor (preset.chart))
        {
            const double before = predictedCents (preset, c, 587.33), after = predictedCents (moved, c, 587.33);
            if (std::abs (before - after) > 0.01)
            {
                std::printf ("FAILED %s on L2-R4, %s: %+.2f vs %+.2f cents\n", preset.name.c_str(), c.name, after, before);
                ++failures;
            }
        }
    }

    // The tuning slide: pulling it out moves the tube below the joint (holes and taper with it) and flattens every
    // note; pushing it back gives the same instrument; and pulled out, its best setting is found where it was.
    for (const auto& preset : presets())
    {
        const double lowest = presetLowestNote (preset);
        auto out = preset;
        setSlide (out, 0.004);
        auto back = out;
        setSlide (back, 0.0);
        for (int i = 0; i < kNumHoles; ++i)
        {
            const auto& hole = preset.holes[(size_t) i];
            if (hole.enabled && std::abs (out.radiusAt (out.holes[(size_t) i].position) - preset.radiusAt (hole.position)) > 1.0e-9)
            {
                std::printf ("FAILED %s: the bore at %s changes width with the slide\n", preset.name.c_str(), kHoleNames[(size_t) i]);
                ++failures;
            }
        }
        for (const auto& c : chartFor (preset.chart))
        {
            const double made = predictedCents (preset, c, lowest);
            if (std::abs (made) >= kCentsNotReachable || ! inRange (preset, c))
                continue;
            const double pulled = predictedCents (out, c, lowest), returned = predictedCents (back, c, lowest);
            if (pulled > made - 1.0 || std::abs (returned - made) > 0.01)
            {
                std::printf ("FAILED %s slide, %s: %+.2f made, %+.2f pulled out 4 mm, %+.2f pushed back\n", preset.name.c_str(),
                             c.name, made, pulled, returned);
                ++failures;
            }
        }
        // A note within a few cents of the reach (kCentsNotReachable) comes in or drops out as the slide moves, and
        // the best setting with it: then the comparison says nothing (the moving reed pipe's twelfth on all holes
        // covered: its played pitch is 75 c below its resonance).
        bool atReach = false;
        for (const auto& c : chartFor (preset.chart))
            atReach = atReach || (inRange (preset, c) && std::abs (std::abs (predictedCents (preset, c, lowest)) - kCentsNotReachable) < 10.0);
        const double made = bestSlide (preset, lowest), pulled = bestSlide (out, lowest);
        if (! atReach && std::abs (pulled - made) > 0.0002)
        {
            std::printf ("FAILED %s: best slide %.2f mm, pulled out 4 mm %.2f mm\n", preset.name.c_str(), made * 1000.0, pulled * 1000.0);
            ++failures;
        }
    }

    std::printf (failures == 0 ? "All preset checks passed\n" : "%d failures\n", failures);
    return failures == 0 ? 0 : 1;
}
