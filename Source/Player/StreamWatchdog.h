// Notices when WARBL's sensor stream has gone silent although it should be running, and says when to open the MIDI
// ports again: an open port can die while the device list still shows WARBL (it dropped off USB and came back), and
// then nothing sent through it arrives. It only counts frames from the app's UI timer, so the frames' way to the
// audio thread is unchanged. Standard library only.

#pragma once

#include <algorithm>
#include <cstdint>

class StreamWatchdog
{
public:
    enum class Stream
    {
        off,           // Turned off by the user, or the simulator plays: silence is as it should be
        notConnected,  // No ports open: finding WARBL is connect()'s job
        expected
    };

    // The first reopening comes after this long without a frame. The stream is renewed every second, so a WARBL that
    // only restarted has had a renewal by then; Bluetooth's pauses are well below it.
    static constexpr double kFirstDelayMs = 1500.0;
    // Each attempt that brings no frames doubles the wait, up to this (a WARBL with too old firmware never streams).
    static constexpr double kMaxDelayMs = 30000.0;
    // Without frames for this long, the readings shown are old.
    static constexpr double kArrivingMs = 500.0;

    // Call regularly, with a count that grows with every frame. True: open the ports again now.
    bool update (double nowMs, Stream stream, uint64_t framesReceived)
    {
        const bool gotFrames = framesReceived != framesSeen;
        framesSeen = framesReceived;
        if (gotFrames)
            lastFrameMs = nowMs;

        if (stream == Stream::off)
        {
            streamed = false;
            delayMs = kFirstDelayMs;
        }
        else if (gotFrames)
        {
            streamed = true;
            delayMs = kFirstDelayMs;
        }

        if (stream != Stream::expected || gotFrames || justOpened)
        {
            justOpened = false;
            silentSinceMs = nowMs;
            return false;
        }

        if (nowMs - silentSinceMs < delayMs)
            return false;
        silentSinceMs = nowMs;
        delayMs = std::min (2.0 * delayMs, kMaxDelayMs);
        return true;
    }

    // The ports were just opened: give them the full wait before the next attempt.
    void portsOpened() { justOpened = true; }

    bool isArriving (double nowMs) const { return nowMs - lastFrameMs < kArrivingMs; }
    // The stream was running and should still be, but no frames come.
    bool hasStopped (double nowMs) const { return streamed && ! isArriving (nowMs); }

private:
    uint64_t framesSeen = 0;
    double lastFrameMs = -1.0e12, silentSinceMs = 0.0, delayMs = kFirstDelayMs;
    bool streamed = false;   // Frames have come since the stream was turned on
    bool justOpened = true;  // Count the silence from the next update
};
