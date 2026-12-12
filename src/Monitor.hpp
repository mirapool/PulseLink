// Monitor mode: log every system / transport message on the MIDI port with
// host timestamps, so DP's actual behaviour can be confirmed before trusting
// any assumption in the bridge.
//
// Output is designed to be pasted back as-is:
//   - every non-clock system message gets its own line (Start, Continue, Stop,
//     SPP with the decoded position, MTC quarter frames, Active Sensing, ...)
//   - the first N clocks after each transport message are printed individually,
//     with their offset from that message (answers "when does the first clock
//     arrive after Continue?")
//   - after that, clocks are summarised once per 24 (one quarter note)
//   - gaps in the clock stream (> timeout) are reported when they start and end
#pragma once

#include "Log.hpp"
#include "MidiInput.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <string>

namespace clocklink
{

class Monitor
{
public:
  Monitor(int clocksAfterTransport, bool allClocks, double gapMs, double quantum)
    : mClocksAfterTransport(clocksAfterTransport)
    , mAllClocks(allClocks)
    , mGapMs(gapMs)
    , mQuantum(quantum)
  {
  }

  void onEvent(const MidiEvent& ev)
  {
    std::lock_guard<std::mutex> lock(mMutex);
    const double t = relMs(ev.timestamp);
    const double late = ticksToMs(ev.received) - ticksToMs(ev.timestamp);
    if (ev.timestampWasZero) mZeroTimestamps++;

    if (ev.status == 0xF8)
    {
      onClock(ev, t, late);
      return;
    }

    char extra[160] = "";
    const char* name = nullptr;
    bool transport = false;
    switch (ev.status)
    {
    case 0xFA: name = "START"; transport = true; break;
    case 0xFB: name = "CONTINUE"; transport = true; break;
    case 0xFC: name = "STOP"; transport = true; break;
    case 0xF2:
    {
      name = "SPP";
      transport = true;
      const int spp = ev.data1 | (ev.data2 << 7);
      const double beats = spp / 4.0;
      const int bar = int(std::floor(beats / mQuantum)) + 1;
      const double beatInBar = std::fmod(beats, mQuantum) + 1.0;
      std::snprintf(extra, sizeof extra,
                    "value=%d sixteenths = %.2f quarter beats = bar %d beat %.2f (quantum %g)",
                    spp, beats, bar, beatInBar, mQuantum);
      break;
    }
    case 0xF1:
      name = "MTC-QF";
      std::snprintf(extra, sizeof extra, "piece=%d value=%d", ev.data1 >> 4, ev.data1 & 0x0F);
      break;
    case 0xF3: name = "SONG-SELECT"; std::snprintf(extra, sizeof extra, "song=%d", ev.data1); break;
    case 0xF6: name = "TUNE-REQUEST"; break;
    case 0xF9: name = "TICK(F9)"; break;
    case 0xFE: name = "ACTIVE-SENSING"; break;
    case 0xFF: name = "RESET"; break;
    case 0x00:
      mOtherMessages++;
      if (mOtherMessages <= 5 || mOtherMessages % 100 == 0)
        std::printf("%12.3f  (non-system UMP type %X status %02X, %llu so far)\n", t,
                    ev.umpType, ev.data1, (unsigned long long)mOtherMessages);
      return;
    default: name = "SYSTEM"; std::snprintf(extra, sizeof extra, "status=%02X", ev.status); break;
    }

    if (transport) flushSummary(); // keep playing/stopped summaries separate
    const double sinceClock = mHaveClock ? t - mLastClockMs : NAN;
    std::printf("%12.3f  %02X %-9s %s%s| since last clock %s ms | clocks since prev transport %llu | rx-ts %+.3f ms%s\n",
                t, ev.status, name, extra, extra[0] ? " " : "",
                mHaveClock ? fmt(sinceClock).c_str() : "n/a",
                (unsigned long long)mClocksSinceTransport, late,
                ev.timestampWasZero ? " (ts=0)" : "");

    if (transport)
    {
      mLastTransportMs = t;
      mLastTransportName = name;
      mClocksSinceTransport = 0;
      mDetailRemaining = mClocksAfterTransport;
      if (ev.status == 0xFA || ev.status == 0xFB) mPlaying = true;
      if (ev.status == 0xFC) mPlaying = false;
    }
    std::fflush(stdout);
  }

  // Called periodically from a timer to report clock stream gaps.
  void tick(uint64_t nowTicks)
  {
    std::lock_guard<std::mutex> lock(mMutex);
    if (!mHaveClock || mInGap) return;
    const double now = relMs(nowTicks);
    if (now - mLastClockMs > mGapMs)
    {
      mInGap = true;
      flushSummary();
      std::printf("%12.3f  -- no clock for > %.0f ms (last clock at %.3f; %llu clocks since %s) --\n",
                  now, mGapMs, mLastClockMs, (unsigned long long)mClocksSinceTransport,
                  mLastTransportName.c_str());
      std::fflush(stdout);
    }
  }

  void onPort(bool connected, const SourceInfo& info)
  {
    std::lock_guard<std::mutex> lock(mMutex);
    std::printf("%12.3f  == %s \"%s\" (display \"%s\", id %d) ==\n",
                relMs(mach_absolute_time()), connected ? "CONNECTED to" : "LOST",
                info.name.c_str(), info.displayName.c_str(), info.uniqueId);
    std::fflush(stdout);
  }

private:
  static std::string fmt(double v)
  {
    char b[32];
    std::snprintf(b, sizeof b, "%.3f", v);
    return b;
  }

  void onClock(const MidiEvent& ev, double t, double late)
  {
    const double interval = mHaveClock ? t - mLastClockMs : NAN;
    if (mInGap)
    {
      std::printf("%12.3f  -- clock resumed after %.3f ms --\n", t, interval);
      mInGap = false;
    }
    mHaveClock = true;
    mLastClockMs = t;
    mClocksSinceTransport++;
    mTotalClocks++;

    if (mAllClocks || mDetailRemaining > 0)
    {
      if (mDetailRemaining > 0) mDetailRemaining--;
      std::printf("%12.3f  F8 clock    #%llu after %s, +%.3f ms after it | interval %s ms | rx-ts %+.3f ms%s\n",
                  t, (unsigned long long)mClocksSinceTransport,
                  mLastTransportName.empty() ? "program start" : mLastTransportName.c_str(),
                  t - mLastTransportMs, std::isnan(interval) ? "n/a" : fmt(interval).c_str(),
                  late, ev.timestampWasZero ? " (ts=0)" : "");
    }

    if (!std::isnan(interval) && interval < mGapMs) // gaps are reported separately
    {
      mSumN++;
      mSum += interval;
      mSumSq += interval * interval;
      if (interval < mMin) mMin = interval;
      if (interval > mMax) mMax = interval;
      if (late > mMaxLate) mMaxLate = late;
    }
    if (mSumN >= 24) flushSummary();
    std::fflush(stdout);
  }

  void flushSummary()
  {
    if (mSumN == 0) return;
    const double mean = mSum / mSumN;
    const double var = std::max(0.0, mSumSq / mSumN - mean * mean);
    std::printf("%12.3f  F8 x%-3d [%s] mean %.3f ms = %.3f BPM | min %.3f max %.3f sd %.3f ms | max rx-ts %+.3f ms | total clocks %llu\n",
                mLastClockMs, mSumN, mPlaying ? "playing" : "stopped", mean,
                60000.0 / (mean * 24.0), mMin, mMax, std::sqrt(var), mMaxLate,
                (unsigned long long)mTotalClocks);
    mSumN = 0;
    mSum = mSumSq = 0;
    mMin = 1e9;
    mMax = 0;
    mMaxLate = -1e9;
  }

  std::mutex mMutex;
  int mClocksAfterTransport;
  bool mAllClocks;
  double mGapMs;
  double mQuantum;

  bool mHaveClock = false;
  bool mInGap = false;
  bool mPlaying = false;
  double mLastClockMs = 0;
  double mLastTransportMs = 0;
  std::string mLastTransportName;
  unsigned long long mClocksSinceTransport = 0;
  unsigned long long mTotalClocks = 0;
  unsigned long long mOtherMessages = 0;
  unsigned long long mZeroTimestamps = 0;
  int mDetailRemaining = 0;

  int mSumN = 0;
  double mSum = 0, mSumSq = 0, mMin = 1e9, mMax = 0, mMaxLate = -1e9;
};

} // namespace clocklink
