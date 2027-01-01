// Connects to WARBL over USB (or Bluetooth) MIDI with JUCE and hands each SysEx message to the stream core
// (Player/StreamCore: decoding, queues to the audio thread and the UI, statistics). Also runs the simulator's timer.

#pragma once

#include <juce_audio_devices/juce_audio_devices.h>

#include "Player/StreamCore.h"
#include "Player/StreamWatchdog.h"

#include <atomic>
#include <mutex>

class StreamReceiver : public StreamCore, private juce::MidiInputCallback, private juce::HighResolutionTimer,
                       private juce::ump::DisconnectionListener
{
public:
    StreamReceiver();
    ~StreamReceiver() override;

    // Opens every MIDI input and output whose name contains "WARBL" (macOS may also list an old Bluetooth
    // pairing or a simulator under that name). Commands go to all of them, except that when a WARBL is on a USB
    // cable they go only to the USB ports: WARBL moves the stream to the port the latest command came on, so a copy
    // over Bluetooth too would pull it onto Bluetooth (3 ms loop, batches). Frames are taken from the first input
    // that streams, or from a USB input as soon as one does. Returns true if at least one input and output were opened.
    //
    // With no ports called WARBL, it looks for WARBL on the other ports (WARBL behind a Bluetooth MIDI adapter keeps
    // the adapter's name), as the protocol suggests: it opens every input, asks each output in turn for WARBL's info,
    // and keeps the output that got an answer and the inputs it came on; the other ports are closed again (on Windows
    // an open port can't be used by other apps). That runs in the background and calls onConnected if WARBL answers.
    // It starts again when the MIDI ports change, otherwise at most every kProbeIntervalMs.
    bool connect();
    bool isProbing() const { return probing; }
    std::function<void()> onConnected;  // On the message thread, when looking found WARBL

    // Test runs (--snapshot) never touch WARBL: connect() then does nothing, so they can't interfere with the
    // user's own copy of the app. Set before the receiver is used.
    static inline std::atomic<bool> leaveDevicesAlone { false };
    void disconnect();
    bool isConnected() const { return ! inputs.empty() && ! outputs.empty(); }  // Ports are open; they may be dead

    // Call regularly on the message thread. True when the open ports no longer reach WARBL, so connect() should open
    // them again and the stream's settings be sent again: the system removed a port, or a stream that should be
    // running is silent (StreamWatchdog, which also spaces the attempts out). JUCE's device list callback isn't
    // enough: a WARBL that drops off USB and is back before JUCE looks leaves the list as it was, so there is no
    // callback, but the ports opened before are dead.
    bool needsReopening (double nowMs);
    bool isArriving (double nowMs) const { return watchdog.isArriving (nowMs); }        // As of the last needsReopening()
    bool hasStreamStopped (double nowMs) const { return watchdog.hasStopped (nowMs); }  // It ran, and should still
    juce::String getPortNames() const;
    juce::String getStreamingPortName() const;  // Empty until frames arrive.

    void setStream (bool on, bool suppressNotes);
    void requestInfo();

    // Also runs the simulator's 2 ms timer (like the firmware's loop over USB), and asks WARBL for its info after.
    void setSimulating (bool shouldSimulate) override;

    // Called on the message thread when an info message arrives.
    std::function<void (const warbl::DeviceInfo&)> onInfo;

private:
    void handleIncomingMidiMessage (juce::MidiInput*, const juce::MidiMessage&) override;
    void hiResTimerCallback() override;
    void disconnected() override { portRemoved = true; }  // An open input's port is gone (message thread)
    void startInputs();
    void sendSysEx (const std::vector<uint8_t>&);

    std::vector<std::unique_ptr<juce::MidiInput>> inputs;
    std::vector<std::unique_ptr<juce::MidiOutput>> outputs;
    std::vector<bool> outputIsUsb;            // Per entry in outputs
    std::vector<juce::MidiInput*> usbInputs;  // Set while the inputs are stopped, read on the MIDI thread
    bool isUsbInput (const void*) const;

    void startProbe (const juce::StringArray& ports);
    void probeNextOutput();
    void stopProbe();
    static juce::StringArray allPortIdentifiers();
    static constexpr int kProbeAnswerMs = 500;      // Wait for WARBL's info after asking one output (Bluetooth: ~30 ms)
    static constexpr double kProbeIntervalMs = 10000.0;
    std::vector<std::unique_ptr<juce::MidiInput>> probeInputs;  // All inputs, while looking
    juce::Array<juce::MidiDeviceInfo> probeOutputs;             // Outputs still to ask
    std::unique_ptr<juce::MidiOutput> probeOutput;              // The output just asked
    std::atomic<bool> probing { false };
    std::mutex answeredLock;
    std::vector<juce::MidiInput*> answered;  // Inputs WARBL's info came on since probeOutput was asked (MIDI thread)
    int probeRun = 0;                        // Tells a pending wait whether its probe is still the current one
    juce::StringArray probedPorts;           // The ports when the last probe started, and when it ended
    double lastProbeEndMs = -1.0e12;
    juce::String lastFoundOutput;            // Asked first next time, so a reconnection is quick

    void requestInfoLater();                 // From the MIDI thread
    std::atomic<bool> infoWanted { false };  // Ask for info again when the next frame arrives
    bool streamOn = false;                   // Message thread
    bool portRemoved = false;                // Message thread
    StreamWatchdog watchdog;                 // Message thread
    std::shared_ptr<bool> alive = std::make_shared<bool> (true);  // Expires with the receiver, for async callbacks.
};
