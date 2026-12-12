#include "MidiInput.hpp"

#include "Log.hpp"

#include <mach/mach_time.h>

#include <algorithm>
#include <cctype>

namespace clocklink
{

namespace
{

std::string cfToStd(CFStringRef s)
{
  if (!s) return {};
  char buf[512];
  if (CFStringGetCString(s, buf, sizeof buf, kCFStringEncodingUTF8)) return buf;
  return {};
}

std::string stringProp(MIDIObjectRef obj, CFStringRef prop)
{
  CFStringRef s = nullptr;
  if (MIDIObjectGetStringProperty(obj, prop, &s) != noErr || !s) return {};
  std::string out = cfToStd(s);
  CFRelease(s);
  return out;
}

std::string lower(std::string s)
{
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return s;
}

// Number of 32-bit words in a UMP message, by message type nibble.
int umpWordCount(uint32_t word)
{
  switch (word >> 28)
  {
  case 0x0: case 0x1: case 0x2: case 0x6: case 0x7: return 1;
  case 0x3: case 0x4: case 0x8: case 0x9: case 0xA: return 2;
  case 0xB: case 0xC: return 3;
  default: return 4; // 0x5, 0xD, 0xE, 0xF
  }
}

} // namespace

MidiInput::MidiInput(std::string portName, EventHandler onEvent, StatusHandler onStatus)
  : mPortName(std::move(portName))
  , mOnEvent(std::move(onEvent))
  , mOnStatus(std::move(onStatus))
{
  OSStatus err = MIDIClientCreateWithBlock(
    CFSTR("clocklink"), &mClient, ^(const MIDINotification* n) {
      switch (n->messageID)
      {
      case kMIDIMsgSetupChanged:
      case kMIDIMsgObjectAdded:
      case kMIDIMsgObjectRemoved:
      case kMIDIMsgPropertyChanged:
        rescan();
        break;
      default:
        break;
      }
    });
  if (err != noErr)
  {
    LOG_ERROR("MIDIClientCreate failed (OSStatus %d)", (int)err);
    return;
  }

  err = MIDIInputPortCreateWithProtocol(
    mClient, CFSTR("clocklink-in"), kMIDIProtocol_1_0, &mPort,
    ^(const MIDIEventList* list, void* /*srcConnRefCon*/) { handleEventList(list); });
  if (err != noErr)
  {
    LOG_ERROR("MIDIInputPortCreateWithProtocol failed (OSStatus %d)", (int)err);
    return;
  }
}

MidiInput::~MidiInput()
{
  if (mPort) MIDIPortDispose(mPort);
  if (mClient) MIDIClientDispose(mClient);
}

SourceInfo MidiInput::infoFor(MIDIEndpointRef ep)
{
  SourceInfo info;
  info.name = stringProp(ep, kMIDIPropertyName);
  info.displayName = stringProp(ep, kMIDIPropertyDisplayName);
  SInt32 v = 0;
  if (MIDIObjectGetIntegerProperty(ep, kMIDIPropertyUniqueID, &v) == noErr) info.uniqueId = v;
  SInt32 off = 0;
  if (MIDIObjectGetIntegerProperty(ep, kMIDIPropertyOffline, &off) == noErr) info.offline = off != 0;
  return info;
}

std::vector<SourceInfo> MidiInput::listSources()
{
  std::vector<SourceInfo> out;
  const ItemCount n = MIDIGetNumberOfSources();
  for (ItemCount i = 0; i < n; ++i)
  {
    MIDIEndpointRef ep = MIDIGetSource(i);
    if (ep) out.push_back(infoFor(ep));
  }
  return out;
}

// Exact (case-insensitive) match on name or display name wins; otherwise the
// first source whose display name contains the requested name.
MIDIEndpointRef MidiInput::findSource(SourceInfo& out) const
{
  const std::string want = lower(mPortName);
  MIDIEndpointRef partial = 0;
  SourceInfo partialInfo;
  const ItemCount n = MIDIGetNumberOfSources();
  for (ItemCount i = 0; i < n; ++i)
  {
    MIDIEndpointRef ep = MIDIGetSource(i);
    if (!ep) continue;
    SourceInfo info = infoFor(ep);
    if (info.offline) continue;
    if (lower(info.name) == want || lower(info.displayName) == want)
    {
      out = info;
      return ep;
    }
    if (!partial && lower(info.displayName).find(want) != std::string::npos)
    {
      partial = ep;
      partialInfo = info;
    }
  }
  if (partial) out = partialInfo;
  return partial;
}

void MidiInput::rescan()
{
  if (!mPort) return;

  SourceInfo found;
  MIDIEndpointRef ep = findSource(found);

  bool lost = false, gained = false;
  SourceInfo lostInfo;
  {
    std::lock_guard<std::mutex> lock(mMutex);
    if (mConnected && (!ep || found.uniqueId != mConnectedInfo.uniqueId))
    {
      MIDIPortDisconnectSource(mPort, mConnected);
      lostInfo = mConnectedInfo;
      mConnected = 0;
      mConnectedInfo = {};
      lost = true;
    }
    if (ep && !mConnected)
    {
      OSStatus err = MIDIPortConnectSource(mPort, ep, nullptr);
      if (err == noErr)
      {
        mConnected = ep;
        mConnectedInfo = found;
        gained = true;
      }
      else
      {
        LOG_ERROR("MIDIPortConnectSource failed (OSStatus %d)", (int)err);
      }
    }
  }
  if (lost && mOnStatus) mOnStatus(false, lostInfo);
  if (gained && mOnStatus) mOnStatus(true, found);
}

bool MidiInput::isConnected() const
{
  std::lock_guard<std::mutex> lock(mMutex);
  return mConnected != 0;
}

void MidiInput::handleEventList(const MIDIEventList* list)
{
  const uint64_t now = mach_absolute_time();
  const MIDIEventPacket* pkt = &list->packet[0];
  for (UInt32 p = 0; p < list->numPackets; ++p)
  {
    MidiEvent ev;
    ev.received = now;
    ev.timestampWasZero = pkt->timeStamp == 0;
    ev.timestamp = ev.timestampWasZero ? now : pkt->timeStamp;

    UInt32 i = 0;
    while (i < pkt->wordCount)
    {
      const uint32_t w = pkt->words[i];
      const int n = umpWordCount(w);
      ev.umpType = static_cast<uint8_t>(w >> 28);
      if (ev.umpType == 0x1)
      {
        ev.status = static_cast<uint8_t>((w >> 16) & 0xFF);
        ev.data1 = static_cast<uint8_t>((w >> 8) & 0x7F);
        ev.data2 = static_cast<uint8_t>(w & 0x7F);
      }
      else
      {
        ev.status = 0;
        ev.data1 = static_cast<uint8_t>((w >> 16) & 0xFF); // raw status byte, for logging
        ev.data2 = 0;
      }
      if (ev.umpType != 0x0 && mOnEvent) mOnEvent(ev); // skip UMP utility/NOOP
      i += static_cast<UInt32>(n);
    }
    pkt = MIDIEventPacketNext(pkt);
  }
}

} // namespace clocklink
