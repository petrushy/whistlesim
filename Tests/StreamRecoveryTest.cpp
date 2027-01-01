// WARBL's stream coming back after the MIDI ports died, through the real StreamReceiver and JUCE on a pretend
// CoreMIDI: this program defines the CoreMIDI functions JUCE calls, so they are used instead of the system's. Nothing
// here reaches real MIDI devices or shows up in other apps, and no WARBL is needed. Time is simulated too. Mac only.

#include "StreamReceiver.h"

#include <Block.h>
#include <CoreMIDI/CoreMIDI.h>

#include <cstdio>
#include <map>

namespace
{
int failures = 0;

void check (bool condition, const char* what, double value)
{
    std::printf ("  %-78s %s (%g)\n", what, condition ? "ok" : "FAILED", value);
    if (! condition)
        ++failures;
}

double nowMs = 1000.0;

//==============================================================================
// A WARBL on one connection (USB or Bluetooth): its two endpoints and what the firmware does with the commands.
struct Device
{
    const char* driver;
    MIDIUniqueID sourceId, destinationId;    // Kept when it comes back, as macOS does for a USB device
    MIDIEndpointRef source = 0, destination = 0;  // New ones each time it appears; 0: not there
    bool streaming = false, suppressing = false, hasStreamFirmware = true;
    double renewedMs = 0.0;
    int configs = 0, infoRequests = 0, seq = 0;
    std::vector<uint8_t> sysEx {};
};

struct Port
{
    bool dead = false;                // Opened before the connection broke: carries nothing, and reports no error
    MIDIReceiveBlock receive = nullptr;
    MIDIEndpointRef connected = 0;
};

Device usb { "com.apple.AppleMIDIUSBDriver", 11, 12 }, bluetooth { "com.apple.AppleMIDIBluetoothDriver", 21, 22 };
std::map<MIDIPortRef, Port> ports;
MIDIObjectRef nextRef = 1000;
MIDINotifyProc notifyProc = nullptr;
int inputsOpened = 0;

Device* deviceOf (MIDIObjectRef endpoint)
{
    for (auto* d : { &usb, &bluetooth })
        if (endpoint != 0 && (endpoint == d->source || endpoint == d->destination))
            return d;
    return nullptr;
}

std::vector<MIDIEndpointRef> endpoints (bool sources)
{
    std::vector<MIDIEndpointRef> result;
    for (auto* d : { &bluetooth, &usb })
        if (const auto e = sources ? d->source : d->destination; e != 0)
            result.push_back (e);
    return result;
}

// Plugging and unplugging. The notifications are returned, so a test can deliver them late.
using Notifications = std::vector<MIDIObjectAddRemoveNotification>;

MIDIObjectAddRemoveNotification notification (MIDINotificationMessageID id, MIDIObjectRef child, MIDIObjectType type)
{
    return { id, sizeof (MIDIObjectAddRemoveNotification), 0, kMIDIObjectType_Other, child, type };
}

Notifications plug (Device& d)
{
    d.source = nextRef++;
    d.destination = nextRef++;
    d.streaming = false;
    return { notification (kMIDIMsgObjectAdded, d.source, kMIDIObjectType_Source),
             notification (kMIDIMsgObjectAdded, d.destination, kMIDIObjectType_Destination) };
}

Notifications unplug (Device& d)
{
    const Notifications result { notification (kMIDIMsgObjectRemoved, d.source, kMIDIObjectType_Source),
                                 notification (kMIDIMsgObjectRemoved, d.destination, kMIDIObjectType_Destination) };
    d.source = d.destination = 0;
    d.streaming = false;
    return result;
}

void deliver (const Notifications& notifications)
{
    for (const auto& n : notifications)
        notifyProc (reinterpret_cast<const MIDINotification*> (&n), nullptr);
}

// A SysEx message from WARBL, as the 6-byte packets (Universal MIDI Packets) CoreMIDI hands out.
void sendFromDevice (const Device& d, uint8_t type, const std::vector<uint8_t>& payload)
{
    auto data = warbl::makeHeader (type);
    data.insert (data.end(), payload.begin(), payload.end());

    alignas (MIDIEventList) char storage[4096] {};
    auto* list = reinterpret_cast<MIDIEventList*> (storage);
    auto* packet = MIDIEventListInit (list, kMIDIProtocol_1_0);
    for (size_t at = 0; at < data.size(); at += 6)
    {
        const auto count = std::min<size_t> (6, data.size() - at);
        const bool first = at == 0, last = at + count == data.size();
        uint8_t bytes[6] {};
        std::copy_n (data.begin() + (std::ptrdiff_t) at, count, bytes);
        const UInt32 status = first && last ? 0 : first ? 1 : last ? 3 : 2;
        const UInt32 words[2] { 0x30000000u | status << 20 | (UInt32) count << 16 | (UInt32) bytes[0] << 8 | bytes[1],
                                (UInt32) bytes[2] << 24 | (UInt32) bytes[3] << 16 | (UInt32) bytes[4] << 8 | bytes[5] };
        packet = MIDIEventListAdd (list, sizeof (storage), packet, 0, 2, words);
    }
    for (auto& [ref, port] : ports)
        if (! port.dead && port.connected != 0 && port.connected == d.source)
            port.receive (list, nullptr);
}

void commandReceived (Device& d)
{
    const auto header = warbl::parseHeader (d.sysEx.data(), d.sysEx.size());
    if (header && header->type == warbl::kConfig)
    {
        const auto flags = d.sysEx[header->size];
        d.streaming = (flags & warbl::kStreamOn) != 0 && d.hasStreamFirmware;
        d.suppressing = (flags & warbl::kSuppressNotes) != 0;
        d.renewedMs = nowMs;
        d.configs++;
    }
    else if (header && header->type == warbl::kRequestInfo)
    {
        d.infoRequests++;
        sendFromDevice (d, warbl::kInfo, warbl::encodeInfoPayload (warbl::SimulatedPlayer::info()));
    }
}
} // namespace

//==============================================================================
// The pretend CoreMIDI.
extern "C"
{
OSStatus MIDIClientCreate (CFStringRef, MIDINotifyProc proc, void*, MIDIClientRef* client)
{
    notifyProc = proc;
    *client = 1;
    return noErr;
}

ItemCount MIDIGetNumberOfSources() { return endpoints (true).size(); }
ItemCount MIDIGetNumberOfDestinations() { return endpoints (false).size(); }
MIDIEndpointRef MIDIGetSource (ItemCount i) { return endpoints (true)[i]; }
MIDIEndpointRef MIDIGetDestination (ItemCount i) { return endpoints (false)[i]; }

OSStatus MIDIObjectGetIntegerProperty (MIDIObjectRef object, CFStringRef property, SInt32* value)
{
    const auto* d = deviceOf (object);
    if (d == nullptr || ! CFEqual (property, kMIDIPropertyUniqueID))
        return kMIDIUnknownProperty;
    *value = object == d->source ? d->sourceId : d->destinationId;
    return noErr;
}

OSStatus MIDIObjectGetStringProperty (MIDIObjectRef object, CFStringRef property, CFStringRef* value)
{
    const auto* d = deviceOf (object);
    if (d == nullptr)
        return kMIDIObjectNotFound;
    if (CFEqual (property, kMIDIPropertyName) || CFEqual (property, kMIDIPropertyDisplayName))
        *value = CFStringCreateCopy (nullptr, CFSTR ("WARBL"));
    else if (CFEqual (property, kMIDIPropertyDriverOwner))
        *value = CFStringCreateWithCString (nullptr, d->driver, kCFStringEncodingUTF8);
    else
        return kMIDIUnknownProperty;
    return noErr;
}

OSStatus MIDIObjectFindByUniqueID (MIDIUniqueID id, MIDIObjectRef* object, MIDIObjectType* type)
{
    for (auto* d : { &usb, &bluetooth })
        if (d->source != 0 && (id == d->sourceId || id == d->destinationId))
        {
            *object = id == d->sourceId ? d->source : d->destination;
            *type = id == d->sourceId ? kMIDIObjectType_Source : kMIDIObjectType_Destination;
            return noErr;
        }
    return kMIDIObjectNotFound;
}

OSStatus MIDIObjectGetDataProperty (MIDIObjectRef, CFStringRef, CFDataRef*) { return kMIDIUnknownProperty; }
OSStatus MIDIObjectSetIntegerProperty (MIDIObjectRef, CFStringRef, SInt32) { return kMIDIUnknownProperty; }

// Endpoints on their own, without a device and entity above them.
OSStatus MIDIEndpointGetEntity (MIDIEndpointRef, MIDIEntityRef*) { return kMIDIObjectNotFound; }
OSStatus MIDIEntityGetDevice (MIDIEntityRef, MIDIDeviceRef*) { return kMIDIObjectNotFound; }
ItemCount MIDIDeviceGetNumberOfEntities (MIDIDeviceRef) { return 0; }
MIDIEntityRef MIDIDeviceGetEntity (MIDIDeviceRef, ItemCount) { return 0; }
ItemCount MIDIEntityGetNumberOfSources (MIDIEntityRef) { return 0; }
ItemCount MIDIEntityGetNumberOfDestinations (MIDIEntityRef) { return 0; }
MIDIEndpointRef MIDIEntityGetSource (MIDIEntityRef, ItemCount) { return 0; }
MIDIEndpointRef MIDIEntityGetDestination (MIDIEntityRef, ItemCount) { return 0; }

OSStatus MIDIInputPortCreateWithProtocol (MIDIClientRef, CFStringRef, MIDIProtocolID, MIDIPortRef* port, MIDIReceiveBlock receive)
{
    *port = nextRef++;
    ports[*port].receive = Block_copy (receive);
    ++inputsOpened;
    return noErr;
}

OSStatus MIDIOutputPortCreate (MIDIClientRef, CFStringRef, MIDIPortRef* port)
{
    *port = nextRef++;
    ports[*port] = {};
    return noErr;
}

OSStatus MIDIPortConnectSource (MIDIPortRef port, MIDIEndpointRef source, void*)
{
    ports.at (port).connected = source;
    return noErr;
}

OSStatus MIDIPortDispose (MIDIPortRef port)
{
    if (const auto p = ports.find (port); p != ports.end())
    {
        if (p->second.receive != nullptr)
            Block_release (p->second.receive);
        ports.erase (p);
    }
    return noErr;
}

OSStatus MIDISendEventList (MIDIPortRef port, MIDIEndpointRef destination, const MIDIEventList* list)
{
    auto* d = deviceOf (destination);
    if (d == nullptr || ports.at (port).dead)
        return noErr;  // Nobody hears it, and nobody is told.
    const auto* packet = list->packet;
    for (UInt32 i = 0; i < list->numPackets; ++i, packet = MIDIEventPacketNext (packet))
        for (UInt32 w = 0; w + 1 < packet->wordCount; w += 2)
        {
            const UInt32 words[2] { packet->words[w], packet->words[w + 1] };
            const auto status = words[0] >> 20 & 15, count = words[0] >> 16 & 15;
            if (status < 2)
                d->sysEx.clear();
            for (UInt32 b = 0; b < count; ++b)
                d->sysEx.push_back ((uint8_t) (b < 2 ? words[0] >> (8 - 8 * b) : words[1] >> (24 - 8 * (b - 2))));
            if (status == 0 || status == 3)
                commandReceived (*d);
        }
    return noErr;
}

// Not used on these macOS versions, but never let them through to the real ones.
OSStatus MIDISend (MIDIPortRef, MIDIEndpointRef, const MIDIPacketList*) { return kMIDINotPermitted; }
OSStatus MIDIReceived (MIDIEndpointRef, const MIDIPacketList*) { return kMIDINotPermitted; }
OSStatus MIDIReceivedEventList (MIDIEndpointRef, const MIDIEventList*) { return kMIDINotPermitted; }
OSStatus MIDISourceCreate (MIDIClientRef, CFStringRef, MIDIEndpointRef*) { return kMIDINotPermitted; }
OSStatus MIDIDestinationCreate (MIDIClientRef, CFStringRef, MIDIReadProc, void*, MIDIEndpointRef*) { return kMIDINotPermitted; }
OSStatus MIDISourceCreateWithProtocol (MIDIClientRef, CFStringRef, MIDIProtocolID, MIDIEndpointRef*) { return kMIDINotPermitted; }
OSStatus MIDIDestinationCreateWithProtocol (MIDIClientRef, CFStringRef, MIDIProtocolID, MIDIEndpointRef*, MIDIReceiveBlock) { return kMIDINotPermitted; }
OSStatus MIDIInputPortCreate (MIDIClientRef, CFStringRef, MIDIReadProc, void*, MIDIPortRef*) { return kMIDINotPermitted; }
OSStatus MIDIEndpointDispose (MIDIEndpointRef) { return noErr; }
} // extern "C"

//==============================================================================
namespace
{
// What MonitorPage does with the receiver: the device list callback and the 30 Hz timer.
struct App
{
    StreamReceiver receiver;
    bool streamOn = true, suppress = true, recovers = true;
    int ticks = 0;
    juce::MidiDeviceListConnection listConnection = juce::MidiDeviceListConnection::make ([this] { tryConnect(); });

    App() { tryConnect(); }

    void tryConnect()
    {
        if (receiver.connect())
        {
            receiver.requestInfo();
            receiver.setStream (streamOn, suppress);
        }
    }

    void tick()
    {
        ++ticks;
        if (receiver.needsReopening (nowMs) && recovers)
            tryConnect();
        if (! receiver.isConnected() && ticks % 30 == 0)
            tryConnect();
        if (receiver.isConnected() && ! receiver.isSimulating() && streamOn && ticks % 30 == 0)
            receiver.setStream (true, suppress);
    }

    // Lets time pass; returns when the first frame came (ms from now), or -1.
    double run (double durationMs)
    {
        const double startMs = nowMs, endMs = nowMs + durationMs;
        const auto before = receiver.getFramesReceived();
        double firstFrameMs = -1.0;
        while (nowMs < endMs)
        {
            nowMs += 1000.0 / 30.0;
            for (auto* d : { &usb, &bluetooth })
            {
                if (d->source != 0 && d->streaming && nowMs - d->renewedMs > 3000.0)
                    d->streaming = false;  // As the firmware does
                if (d->source != 0 && d->streaming)
                {
                    warbl::SensorFrame frame;
                    frame.seq = (decltype (frame.seq)) d->seq++;
                    sendFromDevice (*d, warbl::kFrame, warbl::encodeFramePayload (frame));
                }
            }
            if (firstFrameMs < 0.0 && receiver.getFramesReceived() != before)
                firstFrameMs = nowMs - startMs;
            tick();
        }
        return firstFrameMs;
    }
};

Notifications operator+ (Notifications a, const Notifications& b)
{
    a.insert (a.end(), b.begin(), b.end());
    return a;
}
} // namespace

int main()
{
    juce::ScopedJuceInitialiser_GUI init;
    plug (usb);
    App app;

    std::printf ("Normal playing:\n");
    {
        const double first = app.run (20000.0);
        check (first >= 0.0 && first < 100.0, "frames come at once (ms)", first);
        check (inputsOpened == 1, "the ports are opened once in 20 s", inputsOpened);
        check (usb.suppressing, "Suppress notes reaches WARBL", usb.suppressing);
    }

    std::printf ("USB drops and is back before the app hears of it:\n");
    {
        app.recovers = false;  // First as it was before: the list looks unchanged, so there is no list callback
        const int before = inputsOpened, configs = usb.configs;
        deliver (unplug (usb) + plug (usb));
        const double first = app.run (10000.0);
        check (first < 0.0 && app.receiver.isConnected(), "without recovery: \"connected\", but silent", first);
        check (inputsOpened == before && usb.configs == configs, "without recovery: the renewals don't reach WARBL", usb.configs - configs);
        app.recovers = true;
        app.run (5000.0);

        usb.infoRequests = 0;
        usb.suppressing = false;
        deliver (unplug (usb) + plug (usb));
        const double back = app.run (5000.0);
        check (back >= 0.0 && back < 150.0, "with recovery: frames are back (ms)", back);
        check (usb.suppressing && usb.infoRequests > 0, "Suppress notes set and info asked for again", usb.infoRequests);
    }

    std::printf ("The ports go dead with WARBL still listed and no notification:\n");
    {
        const int before = inputsOpened;
        usb.infoRequests = 0;
        for (auto& [ref, port] : ports)
            port.dead = true;
        const double back = app.run (10000.0);
        check (back > 1000.0 && back < 1700.0, "frames are back after the watchdog's wait (ms)", back);
        check (inputsOpened == before + 1, "with one reopening", inputsOpened - before);
        check (usb.suppressing && usb.infoRequests > 0, "Suppress notes set and info asked for again", usb.infoRequests);
    }

    std::printf ("WARBL restarts with its ports intact:\n");
    {
        const int before = inputsOpened;
        usb.streaming = false;
        const double back = app.run (5000.0);
        check (back >= 0.0 && back < 1100.0 && inputsOpened == before, "the next renewal is enough, nothing reopened (ms)", back);
    }

    std::printf ("Between USB and Bluetooth:\n");
    {
        deliver (unplug (usb) + plug (bluetooth));
        double back = app.run (3000.0);
        check (back >= 0.0 && back < 1100.0 && bluetooth.streaming, "cable pulled, Bluetooth plays (ms)", back);
        const int configs = bluetooth.configs;
        deliver (plug (usb));
        back = app.run (5000.0);
        check (usb.streaming && back >= 0.0 && back < 1100.0, "cable back, USB plays (ms)", back);
        check (bluetooth.configs == configs, "and nothing is sent over Bluetooth", bluetooth.configs - configs);
        deliver (unplug (usb) + unplug (bluetooth));
        app.run (60000.0);
        check (! app.receiver.isConnected(), "both gone for a minute: not connected", app.receiver.isConnected());
        deliver (plug (usb));
        back = app.run (3000.0);
        check (back >= 0.0 && back < 1100.0, "plugged in again (ms)", back);
    }

    std::printf ("Silence on purpose:\n");
    {
        app.streamOn = false;
        app.receiver.setStream (false, false);
        app.run (100.0);
        int before = inputsOpened;
        const double first = app.run (60000.0);
        check (first < 0.0 && inputsOpened == before && ! usb.streaming, "Stream off stays off, nothing reopened", inputsOpened - before);
        deliver (unplug (usb) + plug (usb));
        app.run (5000.0);
        check (! usb.streaming, "also when WARBL comes back meanwhile", usb.streaming);
        app.streamOn = true;
        app.receiver.setStream (true, true);
        const double on = app.run (3000.0);
        check (on >= 0.0 && on < 100.0, "Stream on works at once (ms)", on);

        // The simulator, without its timer: this only checks that the watchdog leaves it alone.
        app.receiver.StreamCore::setSimulating (true);
        before = inputsOpened;
        app.run (60000.0);
        check (inputsOpened == before, "simulating: nothing reopened", inputsOpened - before);
        app.receiver.StreamCore::setSimulating (false);
        const double real = app.run (3000.0);
        check (real >= 0.0 && real < 1100.0, "WARBL plays after it (ms)", real);
    }

    std::printf ("A WARBL that never streams (old firmware):\n");
    {
        usb.hasStreamFirmware = false;
        deliver (unplug (usb) + plug (usb));
        app.run (100.0);
        const int before = inputsOpened;
        app.run (600000.0);
        check (inputsOpened - before <= 25, "reopened ever more rarely: times in 10 minutes", inputsOpened - before);
    }

    std::printf (failures == 0 ? "All stream recovery tests passed\n" : "%d failures\n", failures);
    return failures == 0 ? 0 : 1;
}
