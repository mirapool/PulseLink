// CoreMIDI input: finds a source by name, connects to it, and reconnects
// automatically when the source disappears and comes back (e.g. the IAC bus
// is removed/re-added, or the IAC driver is toggled off and on).
//
// Messages are delivered as MIDI 1.0 UMP words (MIDIInputPortCreateWithProtocol),
// which means system realtime bytes arrive as their own 32-bit words and never
// need to be fished out of a byte stream with running status.
#pragma once

#include <CoreMIDI/CoreMIDI.h>

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace clocklink
{

struct MidiEvent
{
  // For system messages (UMP type 1): status = 0xF1..0xFF, data1/data2 = data.
  // For anything else: status = 0, umpType = message type nibble.
  uint8_t status = 0;
  uint8_t data1 = 0;
  uint8_t data2 = 0;
  uint8_t umpType = 0;
  uint64_t timestamp = 0;   // host ticks; packet timestamp, or receive time if 0
  uint64_t received = 0;    // host ticks when the callback ran
  bool timestampWasZero = false;
};

struct SourceInfo
{
  std::string name;        // kMIDIPropertyName (e.g. "Pulse")
  std::string displayName; // kMIDIPropertyDisplayName (e.g. "IAC Driver Pulse")
  int32_t uniqueId = 0;
  bool offline = false;
};

class MidiInput
{
public:
  using EventHandler = std::function<void(const MidiEvent&)>;
  using StatusHandler = std::function<void(bool connected, const SourceInfo&)>;

  // Must be constructed on the main thread; CoreMIDI notifications are
  // delivered on the run loop of the thread that created the client.
  MidiInput(std::string portName, EventHandler onEvent, StatusHandler onStatus);
  ~MidiInput();

  MidiInput(const MidiInput&) = delete;
  MidiInput& operator=(const MidiInput&) = delete;

  static std::vector<SourceInfo> listSources();

  // Scan sources and (re)connect. Called on startup and on every CoreMIDI
  // setup notification.
  void rescan();

  bool isConnected() const;

private:
  static SourceInfo infoFor(MIDIEndpointRef ep);
  MIDIEndpointRef findSource(SourceInfo& out) const;
  void handleEventList(const MIDIEventList* list);

  std::string mPortName;
  EventHandler mOnEvent;
  StatusHandler mOnStatus;

  MIDIClientRef mClient = 0;
  MIDIPortRef mPort = 0;

  mutable std::mutex mMutex;
  MIDIEndpointRef mConnected = 0;
  SourceInfo mConnectedInfo;
};

} // namespace clocklink
