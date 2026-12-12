// MIDI clock -> Ableton Link bridge.
//
// DP is the master. All decisions happen on the CoreMIDI receive thread, using
// CoreMIDI's host timestamps converted to Link's clock (both are
// mach_absolute_time), so OS scheduling latency does not end up in the timing.
//
// Transport:
//   Start (FA)      -> position = 0, play
//   Continue (FB)   -> play from the last known position (SPP or where we stopped)
//   Stop (FC)       -> stop
//   SPP (F2)        -> remember position; if it arrives while playing, re-anchor
//                      at the next clock
//   Play is published to Link immediately at the message timestamp, with the
//   song position mapped to that time. The first clock after Start/Continue
//   (which by the MIDI spec is the first tick at that position) then fine-tunes
//   the beat/time mapping.
//
// Tempo/phase while playing: every clock k after the anchor is DP beat
//   anchorBeat + k/24. The fitted (de-jittered) clock time is compared with the
//   Link timeline; tempo is updated when it moves by more than a small
//   hysteresis, and the beat/time mapping is forced back when the phase error
//   exceeds the tolerance.
#pragma once

#include "TempoTracker.hpp"

#include <ableton/Link.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>

namespace clocklink
{

struct MidiEvent;
struct SourceInfo;

struct BridgeConfig
{
  double quantum = 4.0;
  double offsetMs = 0.0;          // + = Link (Pulse) later, - = earlier
  double timeoutMs = 250.0;       // clock-loss watchdog
  double phaseToleranceMs = 1.0;  // force beat mapping when error exceeds this
  double tempoToleranceBpm = 0.01;
  std::size_t tempoWindow = 24;   // clocks in the regression window
  double stepThreshold = 0.04;    // relative interval change that counts as a tempo jump
  double initialBpm = 120.0;
  // true: Link transport starts at the timestamp of the first clock after
  // Start/Continue (DP sends Continue 30-130 ms before that clock).
  // false: start at the Start/Continue message time and correct on the first clock.
  bool startOnFirstClock = true;
  // Hold Link at the next tick when a clock is overdue. Off by default: on a DP
  // pause the hold drives the Link tempo down to ~1/4 before the watchdog stops
  // it, and that left the Soundbrenner app out of time until it was restarted.
  bool overdueHold = false;
  bool pauseResume = true; // clock restarting after a timeout stop resumes Link
  bool playOnBeat = false; // mid-beat start: report Link "playing" from the next whole beat
  // A Stop is held this long (receive time) before Link is stopped. DP 12
  // relocates while playing by sending Stop + SPP + Continue in one burst; if
  // the Continue follows, the Stop never reaches Link.
  double stopSettleMs = 5.0;
  bool enableLink = true; // false: tests (Link stays off the network)
};

class Bridge
{
public:
  explicit Bridge(const BridgeConfig& cfg);
  ~Bridge();

  void onEvent(const MidiEvent& ev);
  void onPort(bool connected, const SourceInfo& info);

  // Called from a timer; stops Link if the clock has gone quiet while playing.
  void watchdog(uint64_t nowTicks);

  void logStatus();

  ableton::Link& link() { return mLink; } // for tests

private:
  std::chrono::microseconds toLink(uint64_t hostTicks) const;
  std::chrono::microseconds secToLink(double sec) const;
  double currentPositionLocked() const;

  void handleClock(uint64_t ticks, uint64_t receivedTicks);
  void handlePlay(uint64_t ticks, bool fromStart);
  void stopLocked(uint64_t ticks, const char* why);
  void holdIfOverdueLocked(uint64_t nowTicks);
  void handleSpp(uint64_t ticks, int sixteenths);
  void finalizeStopLocked();

  BridgeConfig mCfg;
  ableton::Link mLink;
  std::chrono::microseconds mOffset;

  std::mutex mMutex;
  TempoTracker mTracker;
  bool mPlaying = false;        // DP transport as we understand it
  double mPosition = 0.0;       // beats; where the next play starts
  double mAnchorBeat = 0.0;     // DP beat of the first clock after (re)anchoring
  long long mClockIndex = -1;   // clocks since anchor; -1 = waiting for first clock
  uint64_t mLastClockTicks = 0;
  bool mHaveClock = false;
  bool mClockLost = false;
  uint64_t mPlayMsgTicks = 0;   // when Start/Continue arrived
  bool mWarnedNoFirstClock = false;
  // Stopped by the clock timeout, not by a Stop message. DP's pause works this
  // way: the clock stops with no message and restarts with no Continue/SPP,
  // from the paused position.
  bool mPaused = false;
  // Stop received while playing, not yet passed to Link (see stopSettleMs).
  bool mStopPending = false;
  uint64_t mStopTicks = 0;
  uint64_t mStopRx = 0;
  // SPP or Continue while playing: checked at the next clock. If DP's new
  // position is where the running timeline already is, nothing changes.
  bool mRelocatePending = false;
  double mRelocateBeat = 0.0;

  // stats
  unsigned long long mCorrections = 0;
  unsigned long long mTempoCommits = 0;
  double mLastErrMs = 0.0;
  unsigned long long mHolds = 0;     // overdue-clock episodes this run
  unsigned long long mDupClocks = 0; // re-sent clocks dropped this run
  unsigned long long mSeamless = 0;  // relocates to the current position this run
  bool mHolding = false;             // currently holding Link at the next tick
  double mLagPeakMs = 0.0;
  double mPreHoldBpm = 0.0;          // Link tempo before the current hold
  bool mPrevClockHeld = false;       // the previous clock also arrived overdue           // decaying peak of (receive - timestamp) for clocks
  std::atomic<std::size_t> mPeers{0};
};

} // namespace clocklink
