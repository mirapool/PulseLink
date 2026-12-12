#include "Bridge.hpp"

#include "Log.hpp"
#include "MidiInput.hpp"

#include <algorithm>
#include <cmath>

namespace clocklink
{

namespace
{
constexpr double kMinBpm = 20.0;
constexpr double kMaxBpm = 999.0;

double ticksToSec(uint64_t ticks)
{
  return ticksToMs(ticks) / 1000.0;
}

std::string barBeat(double beats, double quantum)
{
  char b[64];
  const double bar = std::floor(beats / quantum) + 1.0;
  const double beat = beats - (bar - 1.0) * quantum + 1.0;
  std::snprintf(b, sizeof b, "bar %.0f beat %.3f", bar, beat);
  return b;
}
} // namespace

Bridge::Bridge(const BridgeConfig& cfg)
  : mCfg(cfg)
  , mLink(cfg.initialBpm)
  , mOffset(std::chrono::microseconds(std::llround(cfg.offsetMs * 1000.0)))
  , mTracker(cfg.tempoWindow, cfg.stepThreshold)
{
  mLink.setNumPeersCallback([this](std::size_t n) {
    mPeers = n;
    LOG_INFO("Link peers: %zu", n);
  });
  mLink.setStartStopCallback([](bool playing) {
    LOG_DEBUG("Link session transport changed: %s", playing ? "playing" : "stopped");
  });
  mLink.setTempoCallback([](double bpm) { LOG_TRACE("Link session tempo: %.3f", bpm); });
  mLink.enableStartStopSync(true);
  mLink.enable(cfg.enableLink);
  LOG_INFO("Link enabled (start/stop sync on), quantum %g, offset %+.1f ms", mCfg.quantum,
           mCfg.offsetMs);

  // Never start out claiming to play.
  auto s = mLink.captureAppSessionState();
  if (s.isPlaying())
  {
    s.setIsPlaying(false, mLink.clock().micros());
    mLink.commitAppSessionState(s);
  }
}

Bridge::~Bridge()
{
  {
    std::lock_guard<std::mutex> lock(mMutex);
    if (mPlaying)
    {
      auto s = mLink.captureAppSessionState();
      s.setIsPlaying(false, mLink.clock().micros());
      mLink.commitAppSessionState(s);
      LOG_INFO("Shutting down: Link transport stopped");
    }
  }
  mLink.enable(false);
}

std::chrono::microseconds Bridge::toLink(uint64_t hostTicks) const
{
  return mLink.clock().ticksToMicros(hostTicks) + mOffset;
}

std::chrono::microseconds Bridge::secToLink(double sec) const
{
  return std::chrono::microseconds(std::llround(sec * 1e6)) + mOffset;
}

double Bridge::currentPositionLocked() const
{
  if (!mPlaying) return mPosition;
  // clockIndex+1 clocks have been received since the anchor.
  const long long n = std::max(0LL, mClockIndex + 1);
  return mAnchorBeat + double(n) / 24.0;
}

void Bridge::onEvent(const MidiEvent& ev)
{
  switch (ev.status)
  {
  case 0xF8: handleClock(ev.timestamp, ev.received); break;
  case 0xFA: handlePlay(ev.timestamp, true); break;
  case 0xFB: handlePlay(ev.timestamp, false); break;
  case 0xFC:
  {
    std::lock_guard<std::mutex> lock(mMutex);
    if (mPlaying && !mStopPending)
    {
      // Held for stopSettleMs: DP 12 sends Stop + SPP + Continue to relocate.
      mStopPending = true;
      mStopTicks = ev.timestamp;
      mStopRx = ev.received;
      LOG_TRACE("STOP received; holding %.0f ms for a following Continue", mCfg.stopSettleMs);
    }
    else if (!mPlaying)
    {
      stopLocked(ev.timestamp, "STOP");
    }
    break;
  }
  case 0xF2: handleSpp(ev.timestamp, ev.data1 | (ev.data2 << 7)); break;
  default: break;
  }
}

void Bridge::handleClock(uint64_t ticks, uint64_t receivedTicks)
{
  std::lock_guard<std::mutex> lock(mMutex);
  // How late clocks are delivered relative to their timestamps; the overdue
  // hold must not fire for a clock that is merely still in transit.
  const double lag = std::max(0.0, ticksToMs(receivedTicks) - ticksToMs(ticks));
  mLagPeakMs = std::max(lag, mLagPeakMs * 0.995);
  // A clock after a Stop with no Continue: the Stop was real.
  if (mStopPending) finalizeStopLocked();

  // A clock at (or before) the time of one already received is a re-send. DP 12
  // repeats clocks after a relocate, one extra copy per relocate. The fastest
  // real clock (999 BPM) is 2.5 ms apart.
  const bool early = mHaveClock && !mClockLost && mPlaying &&
                     ticksToMs(ticks) - ticksToMs(mLastClockTicks) < 1.0;

  bool jumped = false;
  if (mPlaying && mRelocatePending)
  {
    mRelocatePending = false;
    const double p = mRelocateBeat;
    auto s = mLink.captureAppSessionState();
    if (mClockIndex >= 0 && s.isPlaying())
    {
      // This clock is the tick at p. Where is the running timeline at its time?
      const double nowBeat = s.beatAtTime(toLink(ticks), mCfg.quantum);
      if (std::fabs(p - nowBeat) <= 0.5 / 24.0)
      {
        ++mSeamless;
        LOG_DEBUG("relocate to %s matches the running position (%+.3f ms): keeping time",
                  barBeat(p, mCfg.quantum).c_str(), (nowBeat - p) * 60000.0 / s.tempo());
      }
      else
      {
        LOG_INFO("LOCATE while playing: %s -> %s", barBeat(nowBeat, mCfg.quantum).c_str(),
                 barBeat(p, mCfg.quantum).c_str());
        mAnchorBeat = p;
        mClockIndex = 0;
        s.forceBeatAtTime(p, toLink(ticks), mCfg.quantum);
        mLink.commitAppSessionState(s);
        jumped = true;
      }
    }
    else
    {
      // Not started yet (or a peer stopped Link): this clock starts at p.
      mAnchorBeat = p;
      mClockIndex = -1;
    }
  }
  const bool dup = early && !jumped && mClockIndex >= 0;
  if (dup)
  {
    ++mDupClocks;
    LOG_TRACE("duplicate clock dropped (%.3f ms after the previous one)",
              ticksToMs(ticks) - ticksToMs(mLastClockTicks));
    return;
  }
  if (jumped)
  {
    mLastClockTicks = ticks;
    mTracker.add(ticksToSec(ticks));
    return;
  }

  if (mClockLost) LOG_INFO("MIDI clock resumed");
  mClockLost = false;
  if (mPaused && !mPlaying)
  {
    // DP pause -> play: the clock restarts with no Continue. The first clock
    // is the tick after the last one before the pause (mPosition).
    mPaused = false;
    mPlaying = true;
    mAnchorBeat = mPosition;
    mClockIndex = -1;
    mPlayMsgTicks = ticks;
    mWarnedNoFirstClock = false;
    LOG_INFO("RESUME: clock restarted without Continue (DP pause) at %s [beat %.3f]",
             barBeat(mPosition, mCfg.quantum).c_str(), mPosition);
  }
  mHaveClock = true;
  mLastClockTicks = ticks;
  const bool endedHold = mHolding;
  mHolding = false;
  // Two overdue clocks in a row mean the tempo really dropped: accept it.
  const bool revertTempo = endedHold && !mPrevClockHeld;
  mPrevClockHeld = endedHold;

  const auto r = mTracker.add(ticksToSec(ticks));
  if (r.stepDetected) LOG_DEBUG("tempo step: following new clock period");
  if (r.rampDetected) LOG_DEBUG("tempo ramp: estimator window shortened");

  if (mPlaying) ++mClockIndex;

  // First clock after Start/Continue: this is where DP's playback actually
  // begins, so this is where Link starts (unless --start-on message).
  if (mPlaying && mClockIndex == 0 && mCfg.startOnFirstClock)
  {
    const auto T = toLink(ticks);
    auto s = mLink.captureAppSessionState();
    // After a pause the estimator has no tempo yet (DP sends no clock while
    // stopped); the next clock supplies it and the phase lock absorbs the rest.
    if (mTracker.valid()) s.setTempo(std::clamp(mTracker.bpm(), kMinBpm, kMaxBpm), T);
    s.forceBeatAtTime(mAnchorBeat, T, mCfg.quantum);
    // Starting mid-beat: optionally make the Link start time the next whole
    // beat, so followers start on a beat. The beat timeline is unchanged.
    auto Tplay = T;
    const double frac = mAnchorBeat - std::floor(mAnchorBeat + 1e-9);
    if (mCfg.playOnBeat && frac > 1e-6)
      Tplay = s.timeAtBeat(std::ceil(mAnchorBeat), mCfg.quantum);
    s.setIsPlaying(true, Tplay);
    mLink.commitAppSessionState(s);
    if (Tplay != T)
      LOG_DEBUG("Link 'playing' from the next whole beat, %.3f ms after the first clock",
                double((Tplay - T).count()) / 1000.0);
    LOG_INFO("Link PLAY at first clock, %.3f ms after the transport message, %s, %.3f BPM%s",
             ticksToMs(ticks) - ticksToMs(mPlayMsgTicks), barBeat(mAnchorBeat, mCfg.quantum).c_str(),
             s.tempo(), mTracker.valid() ? "" : " (tempo from next clock)");
    return;
  }

  if (!mTracker.valid() && !mPlaying) return;
  // A single deviant interval may be jitter or the start of a tempo jump; don't
  // move Link on it. The next clock either confirms the jump or not.
  if (r.suspect && mClockIndex != 0)
  {
    LOG_TRACE("deviant clock interval; holding corrections for one clock");
    return;
  }

  const bool fitted = mTracker.valid();
  const auto T = fitted ? secToLink(mTracker.fittedLatest()) : toLink(ticks);
  // While stopped nothing depends on phase, so don't publish a tempo until
  // there are enough clocks to trust it (avoids blips when the clock appears).
  const bool enough = mPlaying || mTracker.size() >= 12;
  double bpm = fitted && enough ? std::clamp(mTracker.bpmForNext(), kMinBpm, kMaxBpm) : 0.0;
  // The interval that just ended was held (overdue): it is not a reliable
  // tempo (DP leaves a long changeover interval at tempo changes). Go back to
  // the tempo from before the hold. If the real tempo is slower, the hold
  // catches it again within its margin; too slow could not be caught at all.
  if (revertTempo && mPlaying && mPreHoldBpm > 0.0)
  {
    bpm = mPreHoldBpm;
    LOG_DEBUG("held clock arrived; next interval at the pre-hold %.3f BPM", bpm);
  }

  auto s = mLink.captureAppSessionState();
  bool changed = false;

  // Tolerances widen with the measured uncertainty, so clock jitter does not
  // turn into a stream of tempo changes / timeline jumps on the Link side.
  const double tempoTol = std::max(mCfg.tempoToleranceBpm, 2.0 * mTracker.bpmStdErr());
  const double phaseTolMs =
    std::max(mCfg.phaseToleranceMs, 3.0 * mTracker.fittedLatestStdErr() * 1000.0);

  if (bpm > 0.0 && (std::fabs(bpm - s.tempo()) > tempoTol || r.stepDetected || r.rampDetected))
  {
    s.setTempo(bpm, T); // keeps the beat at T continuous
    changed = true;
    ++mTempoCommits;
  }

  if (mPlaying)
  {
    const double dpBeat = mAnchorBeat + double(mClockIndex) / 24.0;
    if (!s.isPlaying())
    {
      s.setIsPlaying(true, T);
      s.forceBeatAtTime(dpBeat, T, mCfg.quantum);
      changed = true;
      LOG_INFO("Link session was stopped by a peer while DP plays; re-asserting play at %s",
               barBeat(dpBeat, mCfg.quantum).c_str());
    }
    else
    {
      const double errMs = (dpBeat - s.beatAtTime(T, mCfg.quantum)) * 60000.0 / s.tempo();
      mLastErrMs = errMs;
      if (std::fabs(errMs) > phaseTolMs)
      {
        s.forceBeatAtTime(dpBeat, T, mCfg.quantum);
        changed = true;
        ++mCorrections;
        if (mClockIndex == 0)
          LOG_INFO("first clock after play: beat mapping moved by %+.3f ms", -errMs);
        else
          LOG_DEBUG("phase correction %+.3f ms at %s", -errMs, barBeat(dpBeat, mCfg.quantum).c_str());
      }
      else if (mClockIndex == 0)
      {
        LOG_DEBUG("first clock after play: within tolerance (%+.3f ms)", -errMs);
      }
    }
    if (mClockIndex % 24 == 0)
      LOG_DEBUG("%s | %.3f BPM (link %.3f) | phase err %+.3f ms (tol %.2f) | jitter %.3f ms | "
                "corrections %llu, tempo commits %llu",
                barBeat(dpBeat, mCfg.quantum).c_str(), bpm, s.tempo(), mLastErrMs, phaseTolMs,
                mTracker.intervalJitter() * 1000.0, mCorrections, mTempoCommits);
  }

  if (changed) mLink.commitAppSessionState(s);
}

void Bridge::handlePlay(uint64_t ticks, bool fromStart)
{
  std::lock_guard<std::mutex> lock(mMutex);
  if (mPlaying)
  {
    // Continue/Start while playing, usually right after a held Stop (+ SPP):
    // DP relocating. Link keeps running; the next clock decides whether the
    // position actually changed.
    const bool afterStop = mStopPending;
    mStopPending = false;
    if (fromStart) mRelocateBeat = 0.0;
    else if (!mRelocatePending) mRelocateBeat = currentPositionLocked();
    mRelocatePending = true;
    LOG_DEBUG("%s%s while playing: relocate to %s, checked at the next clock",
              afterStop ? "STOP + " : "", fromStart ? "START" : "CONTINUE",
              barBeat(mRelocateBeat, mCfg.quantum).c_str());
    return;
  }
  if (fromStart) mPosition = 0.0;

  // The interval spanning the transport message (DP: 31-134 ms after Continue)
  // is not a clock period; start the tempo estimate fresh from the first clock.
  if (!mPlaying) mTracker.reset();
  mPlaying = true;
  mPaused = false;
  mAnchorBeat = mPosition;
  mClockIndex = -1;
  mPlayMsgTicks = ticks;
  mWarnedNoFirstClock = false;

  if (mCfg.startOnFirstClock)
  {
    LOG_INFO("%s at %s [beat %.3f]: armed, Link starts on the next clock",
             fromStart ? "START" : "CONTINUE", barBeat(mPosition, mCfg.quantum).c_str(), mPosition);
    return;
  }

  const auto T = toLink(ticks);
  auto s = mLink.captureAppSessionState();
  if (mTracker.valid()) s.setTempo(std::clamp(mTracker.bpm(), kMinBpm, kMaxBpm), T);
  s.setIsPlaying(true, T);
  s.forceBeatAtTime(mPosition, T, mCfg.quantum);
  mLink.commitAppSessionState(s);

  LOG_INFO("PLAY (%s) at %s [beat %.3f], %.3f BPM%s", fromStart ? "Start" : "Continue",
           barBeat(mPosition, mCfg.quantum).c_str(), mPosition, s.tempo(),
           mTracker.valid() ? "" : " (no clock yet, using Link tempo)");
}

// Caller holds mMutex.
void Bridge::stopLocked(uint64_t ticks, const char* why)
{
  const bool wasPlaying = mPlaying;
  mPaused = false; // a real Stop ends a pause; the clock timeout sets it again
  mStopPending = false;
  mRelocatePending = false;
  if (mPlaying) mPosition = currentPositionLocked();
  mPlaying = false;
  mClockIndex = -1;

  auto s = mLink.captureAppSessionState();
  if (mHolding && mPreHoldBpm > 0.0)
  {
    // The clock vanished mid-hold: don't leave the session at the hold tempo.
    s.setTempo(mPreHoldBpm, toLink(ticks));
  }
  if (s.isPlaying() || wasPlaying || mHolding)
  {
    s.setIsPlaying(false, toLink(ticks));
    mLink.commitAppSessionState(s);
  }
  if (wasPlaying)
    LOG_INFO("STOP (%s) at %s [beat %.3f]; phase corrections this run: %llu, overdue holds: %llu, "
             "relocates kept in time: %llu, duplicate clocks dropped: %llu",
             why, barBeat(mPosition, mCfg.quantum).c_str(), mPosition, mCorrections, mHolds,
             mSeamless, mDupClocks);
  else
    LOG_DEBUG("%s while already stopped", why);
  mCorrections = 0;
  mHolds = 0;
  mSeamless = 0;
  mDupClocks = 0;
  mHolding = false;
  mPrevClockHeld = false;
}

void Bridge::handleSpp(uint64_t /*ticks*/, int sixteenths)
{
  std::lock_guard<std::mutex> lock(mMutex);
  const double p = sixteenths / 4.0;
  if (mPlaying)
  {
    // Checked at the next clock (or applied by the held Stop if no Continue follows).
    mRelocatePending = true;
    mRelocateBeat = p;
    LOG_DEBUG("SPP while playing: %s, checked at the next clock", barBeat(p, mCfg.quantum).c_str());
    return;
  }
  // DP 12 repeats the SPP every 750 ms while stopped; only log a change.
  if (p != mPosition)
    LOG_INFO("LOCATE (SPP %d) -> %s [beat %.3f]", sixteenths, barBeat(p, mCfg.quantum).c_str(), p);
  else
    LOG_TRACE("SPP repeated: %s", barBeat(p, mCfg.quantum).c_str());
  mPosition = p;
}

// Caller holds mMutex. The held Stop was not followed by Continue: stop Link.
void Bridge::finalizeStopLocked()
{
  const bool havePos = mRelocatePending;
  const double pos = mRelocateBeat;
  stopLocked(mStopTicks, "STOP");
  if (havePos && pos != mPosition)
  {
    LOG_INFO("LOCATE (SPP) -> %s [beat %.3f]", barBeat(pos, mCfg.quantum).c_str(), pos);
    mPosition = pos;
  }
}

// DP cannot be past its next clock before it has sent it. If that clock is
// overdue (a slow-down, or the long interval DP leaves when its tempo changes),
// Link would otherwise run ahead at the old tempo. Pin Link's beat at the next
// tick and lower its tempo to the fastest value consistent with "no clock yet";
// when the clock arrives the normal path takes over with only a small error.
void Bridge::holdIfOverdueLocked(uint64_t nowTicks)
{
  if (!mPlaying || mClockIndex < 0 || !mHaveClock || mClockLost) return;
  const double sinceMs = ticksToMs(nowTicks) - ticksToMs(mLastClockTicks);
  if (sinceMs >= mCfg.timeoutMs) return; // clock loss is the watchdog's job

  auto s = mLink.captureAppSessionState();
  if (!s.isPlaying()) return;
  const double expectedMs = 60000.0 / (24.0 * s.tempo());
  const double marginMs =
    1.0 + 2.0 * mLagPeakMs + std::max(0.04 * expectedMs, 3000.0 * mTracker.intervalJitter());
  if (sinceMs <= expectedMs + marginMs) return;

  const double nextBeat = mAnchorBeat + double(mClockIndex + 1) / 24.0;
  const auto T = toLink(nowTicks);
  if (s.beatAtTime(T, mCfg.quantum) <= nextBeat) return;

  if (!mHolding) mPreHoldBpm = s.tempo();
  // Never drop below a quarter of the pre-hold tempo: a real slow-down shows up
  // as the next clock; a vanished clock is the 250 ms watchdog's job.
  const double bpmMax = std::clamp(60000.0 / (24.0 * sinceMs),
                                   std::max(kMinBpm, mPreHoldBpm / 4.0), kMaxBpm);
  s.setTempo(bpmMax, T);
  s.forceBeatAtTime(nextBeat, T, mCfg.quantum);
  mLink.commitAppSessionState(s);
  if (!mHolding)
  {
    mHolding = true;
    ++mHolds;
    LOG_DEBUG("clock overdue (%.2f ms, expected %.2f): holding Link at the next tick",
              sinceMs, expectedMs);
  }
}

void Bridge::watchdog(uint64_t nowTicks)
{
  std::lock_guard<std::mutex> lock(mMutex);
  if (mStopPending && ticksToMs(nowTicks) - ticksToMs(mStopRx) >= mCfg.stopSettleMs)
    finalizeStopLocked();
  if (mCfg.overdueHold) holdIfOverdueLocked(nowTicks);
  if (mPlaying && mClockIndex < 0 && !mWarnedNoFirstClock &&
      ticksToMs(nowTicks) - ticksToMs(mPlayMsgTicks) > std::max(1000.0, mCfg.timeoutMs))
  {
    mWarnedNoFirstClock = true;
    LOG_WARN("transport says play but no MIDI clock has arrived for 1 s - is DP set to "
             "generate beat clocks on this port?");
  }
  if (!mHaveClock || mClockLost) return;
  const double quietMs = ticksToMs(nowTicks) - ticksToMs(mLastClockTicks);
  if (quietMs <= mCfg.timeoutMs) return;

  mClockLost = true;
  mTracker.reset();
  if (mPlaying)
  {
    LOG_WARN("no MIDI clock for %.0f ms while playing -> stopping Link", quietMs);
    stopLocked(nowTicks, "clock timeout");
    mPaused = mCfg.pauseResume;
    if (mPaused) LOG_INFO("  (a DP pause looks like this: Link resumes from %s when the clock restarts)",
             barBeat(mPosition, mCfg.quantum).c_str());
  }
  else
  {
    LOG_DEBUG("MIDI clock idle (%.0f ms)", quietMs);
  }
}

void Bridge::onPort(bool connected, const SourceInfo& info)
{
  std::lock_guard<std::mutex> lock(mMutex);
  if (connected)
  {
    LOG_INFO("MIDI connected: \"%s\" (%s)", info.name.c_str(), info.displayName.c_str());
    return;
  }
  LOG_WARN("MIDI source lost: \"%s\"; waiting for it to come back", info.name.c_str());
  mTracker.reset();
  mHaveClock = false;
  if (mPlaying) stopLocked(mach_absolute_time(), "MIDI port lost");
  mPaused = false;
}

void Bridge::logStatus()
{
  std::lock_guard<std::mutex> lock(mMutex);
  auto s = mLink.captureAppSessionState();
  LOG_INFO("status: DP %s at %s | clock %s %.3f BPM | Link %s %.3f BPM, %zu peer(s)",
           mPlaying ? "playing" : "stopped",
           barBeat(currentPositionLocked(), mCfg.quantum).c_str(),
           mTracker.valid() ? "ok" : "none", mTracker.bpm(), s.isPlaying() ? "playing" : "stopped",
           s.tempo(), mPeers.load());
}

} // namespace clocklink
