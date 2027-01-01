#include "StreamReceiver.h"

#if JUCE_MAC || JUCE_IOS
 #include <CoreMIDI/CoreMIDI.h>
#endif

#include <algorithm>
#include <utility>

namespace
{
// Whether a MIDI port is on a USB cable. Both of WARBL's ports are called "WARBL", so the name can't tell. On Apple
// platforms JUCE's identifier ends with the endpoint's CoreMIDI unique ID, and the device's driver says USB or
// Bluetooth. Elsewhere this returns false, so commands keep going to every port.
bool isUsbPort (const juce::MidiDeviceInfo& device)
{
   #if JUCE_MAC || JUCE_IOS
    const auto id = (MIDIUniqueID) device.identifier.fromLastOccurrenceOf (" ", false, false).getLargeIntValue();
    MIDIObjectRef object = 0;
    MIDIObjectType type {};
    if (MIDIObjectFindByUniqueID (id, &object, &type) != noErr || object == 0)
        return false;

    MIDIEntityRef entity = 0;
    MIDIDeviceRef midiDevice = 0;
    if (MIDIEndpointGetEntity ((MIDIEndpointRef) object, &entity) == noErr && entity != 0)
        MIDIEntityGetDevice (entity, &midiDevice);

    CFStringRef driver = nullptr;
    if (MIDIObjectGetStringProperty (midiDevice != 0 ? midiDevice : object, kMIDIPropertyDriverOwner, &driver) != noErr
        || driver == nullptr)
        return false;
    const auto owner = juce::String::fromCFString (driver);
    CFRelease (driver);
    return owner.containsIgnoreCase ("USB");  // com.apple.AppleMIDIUSBDriver
   #else
    juce::ignoreUnused (device);
    return false;
   #endif
}
}

StreamReceiver::StreamReceiver()
{
    // Info arrives on the MIDI (or timer) thread; the app wants it on the message thread.
    onInfoReceived = [this] (const warbl::DeviceInfo& info)
    {
        juce::MessageManager::callAsync ([this, weakAlive = std::weak_ptr<bool> (alive), info]
        {
            if (weakAlive.lock() != nullptr && onInfo)  // The receiver may be gone by the time this runs.
                onInfo (info);
        });
    };
}

StreamReceiver::~StreamReceiver()
{
    stopTimer();
    disconnect();
}

bool StreamReceiver::connect()
{
    if (leaveDevicesAlone || probing)
        return false;  // A probe holds every input open; once it ends, the next call looks for ports called WARBL again.

    disconnect();
    for (const auto& d : juce::MidiInput::getAvailableDevices())
        if (d.name.containsIgnoreCase ("WARBL"))
            if (auto in = juce::MidiInput::openDevice (d.identifier, this))
            {
                if (isUsbPort (d))
                    usbInputs.push_back (in.get());
                inputs.push_back (std::move (in));
            }

    for (const auto& d : juce::MidiOutput::getAvailableDevices())
        if (d.name.containsIgnoreCase ("WARBL"))
            if (auto out = juce::MidiOutput::openDevice (d.identifier))
            {
                outputIsUsb.push_back (isUsbPort (d));
                outputs.push_back (std::move (out));
            }

    if (! isConnected())
    {
        disconnect();
        const auto ports = allPortIdentifiers();
        if (ports != probedPorts || juce::Time::getMillisecondCounterHiRes() - lastProbeEndMs >= kProbeIntervalMs)
            startProbe (ports);
        return false;
    }

    startInputs();
    return true;
}

void StreamReceiver::startInputs()
{
    resetStats();
    portRemoved = false;
    watchdog.portsOpened();
    for (auto& in : inputs)
    {
        in->addDisconnectionListener (*this);
        in->start();
    }
}

bool StreamReceiver::needsReopening (double nowMs)
{
    using Stream = StreamWatchdog::Stream;
    const auto stream = isSimulating() ? Stream::off
                      : ! isConnected() ? Stream::notConnected
                      : streamOn ? Stream::expected : Stream::off;
    const bool silent = watchdog.update (nowMs, stream, getFramesReceived());
    return isConnected() && (std::exchange (portRemoved, false) || silent);
}

void StreamReceiver::disconnect()
{
    stopProbe();
    for (auto& in : inputs)
        in->stop();
    inputs.clear();
    usbInputs.clear();
    outputs.clear();
    outputIsUsb.clear();
    portRemoved = false;
    forgetStreamingSource();
    streamOn = false;
}

juce::StringArray StreamReceiver::allPortIdentifiers()
{
    juce::StringArray ports;
    for (const auto& d : juce::MidiInput::getAvailableDevices())
        ports.add ("in " + d.identifier);
    for (const auto& d : juce::MidiOutput::getAvailableDevices())
        ports.add ("out " + d.identifier);
    return ports;
}

void StreamReceiver::startProbe (const juce::StringArray& ports)
{
    probedPorts = ports;
    lastProbeEndMs = juce::Time::getMillisecondCounterHiRes();  // In case there is nothing to ask

    for (const auto& d : juce::MidiInput::getAvailableDevices())
        if (auto in = juce::MidiInput::openDevice (d.identifier, this))
            probeInputs.push_back (std::move (in));  // A port another app has open (on Windows) is skipped.
    probeOutputs = juce::MidiOutput::getAvailableDevices();
    for (int i = 0; i < probeOutputs.size(); ++i)
        if (probeOutputs[i].identifier == lastFoundOutput)
            probeOutputs.move (i, 0);
    if (probeInputs.empty() || probeOutputs.isEmpty())
    {
        stopProbe();
        return;
    }

    probing = true;
    ++probeRun;
    for (auto& in : probeInputs)
        in->start();
    probeNextOutput();
}

// One output at a time, so the answer tells which output reaches WARBL (an adapter's ports may not share a name).
void StreamReceiver::probeNextOutput()
{
    probeOutput.reset();
    while (probeOutput == nullptr && ! probeOutputs.isEmpty())
        probeOutput = juce::MidiOutput::openDevice (probeOutputs.removeAndReturn (0).identifier);
    if (probeOutput == nullptr)
    {
        stopProbe();  // Nobody answered.
        return;
    }

    {
        const std::scoped_lock lock (answeredLock);
        answered.clear();
    }
    // Only WARBL answers this: other devices ignore SysEx with another manufacturer's ID.
    for (const auto& command : requestInfoCommands())
        probeOutput->sendMessageNow (juce::MidiMessage::createSysExMessage (command.data(), (int) command.size()));

    juce::Timer::callAfterDelay (kProbeAnswerMs, [this, weakAlive = std::weak_ptr<bool> (alive), run = probeRun]
    {
        if (weakAlive.lock() == nullptr || ! probing || run != probeRun)
            return;  // The receiver is gone, or this probe was stopped.

        std::vector<juce::MidiInput*> found;
        {
            const std::scoped_lock lock (answeredLock);
            found = answered;
        }
        if (found.empty())
        {
            probeNextOutput();
            return;
        }

        // WARBL found: keep the inputs its answer came on and the output asked, close the rest.
        for (auto& in : probeInputs)
            in->stop();
        probing = false;
        ++probeRun;
        for (auto& in : probeInputs)
            if (std::find (found.begin(), found.end(), in.get()) != found.end())
            {
                if (isUsbPort (in->getDeviceInfo()))
                    usbInputs.push_back (in.get());
                inputs.push_back (std::move (in));
            }
        probeInputs.clear();
        probeOutputs.clear();
        lastFoundOutput = probeOutput->getIdentifier();
        outputIsUsb.push_back (isUsbPort (probeOutput->getDeviceInfo()));
        outputs.push_back (std::move (probeOutput));
        lastProbeEndMs = juce::Time::getMillisecondCounterHiRes();

        startInputs();
        if (onConnected)
            onConnected();
    });
}

void StreamReceiver::stopProbe()
{
    if (probing)
        lastProbeEndMs = juce::Time::getMillisecondCounterHiRes();
    probing = false;
    ++probeRun;
    for (auto& in : probeInputs)
        in->stop();
    probeInputs.clear();
    probeOutputs.clear();
    probeOutput.reset();
}

bool StreamReceiver::isUsbInput (const void* in) const
{
    return std::find (usbInputs.begin(), usbInputs.end(), in) != usbInputs.end();
}

juce::String StreamReceiver::getPortNames() const
{
    juce::StringArray names;
    for (const auto& in : inputs)
        names.add (in->getName());
    return names.joinIntoString (", ");
}

juce::String StreamReceiver::getStreamingPortName() const
{
    if (isSimulating())
        return "built-in simulator";

    const auto* source = getStreamingSource();
    for (const auto& in : inputs)
        if (in.get() == source)
            return in->getName();
    return {};
}

void StreamReceiver::setStream (bool on, bool suppressNotes)
{
    if (on && ! streamOn)
        infoWanted = true;  // See requestInfoLater()
    streamOn = on;
    for (const auto& command : streamCommands (on, suppressNotes))
        sendSysEx (command);
}

void StreamReceiver::requestInfo()
{
    for (const auto& command : requestInfoCommands())
        sendSysEx (command);
}

void StreamReceiver::sendSysEx (const std::vector<uint8_t>& data)
{
    const auto message = juce::MidiMessage::createSysExMessage (data.data(), (int) data.size());
    const bool usbOnly = std::find (outputIsUsb.begin(), outputIsUsb.end(), true) != outputIsUsb.end();
    for (size_t i = 0; i < outputs.size(); ++i)
        if (! usbOnly || outputIsUsb[i])
            outputs[i]->sendMessageNow (message);
}

void StreamReceiver::handleIncomingMidiMessage (juce::MidiInput* source, const juce::MidiMessage& message)
{
    const double nowMs = juce::Time::getMillisecondCounterHiRes();
    if (! message.isSysEx())
        return;

    const auto* data = message.getSysExData();
    const auto size = (size_t) message.getSysExDataSize();
    const auto type = warbl::messageType (data, size);

    // While looking for WARBL, only note which inputs its info came on (see probeNextOutput()).
    if (probing)
    {
        if (type && *type == warbl::kInfo)
        {
            const std::scoped_lock lock (answeredLock);
            if (std::find (answered.begin(), answered.end(), source) == answered.end())
                answered.push_back (source);
        }
        return;
    }

    const bool isFrames = type && (*type == warbl::kFrame || *type == warbl::kBatch);

    // The core stays with the first port that streams; move it to a USB port when one starts streaming (WARBL
    // switching from Bluetooth to the cable).
    if (isFrames && ! isSimulating())
    {
        const auto* current = getStreamingSource();
        if (current != nullptr && current != source && isUsbInput (source) && ! isUsbInput (current))
        {
            forgetStreamingSource();
            resetStats();
            infoWanted = true;
        }
    }

    handleSysEx (data, size, nowMs, source);

    if (isFrames && getStreamingSource() == source && infoWanted.exchange (false))
        requestInfoLater();
}

// WARBL's info gives the loop period it expects (2 ms, or 3 ms with a BLE connection), but it's sent only when asked,
// and the first request goes out before the stream starts, while BLE may still be connected; a USB stream then drops
// BLE. So ask again once frames arrive (and when they move to another port), on the message thread.
void StreamReceiver::requestInfoLater()
{
    juce::MessageManager::callAsync ([this, weakAlive = std::weak_ptr<bool> (alive)]
    {
        if (weakAlive.lock() != nullptr && ! isSimulating())
            requestInfo();
    });
}

void StreamReceiver::setSimulating (bool shouldSimulate)
{
    if (shouldSimulate == isSimulating())
        return;

    if (shouldSimulate)
    {
        StreamCore::setSimulating (true);
        startTimer (2);  // Like the firmware's 2 ms loop over USB.
    }
    else
    {
        stopTimer();
        StreamCore::setSimulating (false);
        requestInfo();
    }
}

void StreamReceiver::hiResTimerCallback()
{
    simulatorTick (juce::Time::getMillisecondCounterHiRes());
}
