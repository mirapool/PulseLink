// Tempo estimation from 24-ppqn MIDI clock timestamps.
//
// A least-squares line is fitted to (clock index, timestamp) over a sliding
// window. The slope is the clock period (-> BPM) and the fitted time of the
// newest clock is a de-jittered phase reference.
//
// Step changes (DP tempo map jumps) are detected when consecutive intervals
// disagree with the fitted period by more than `stepThreshold`; the window is
// then cut back to the new intervals so the estimate snaps to the new tempo
// within ~2 clocks instead of drifting over a whole window. A single deviant
// interval is treated as jitter and does not reset anything.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <deque>

namespace clocklink
{

class TempoTracker
{
public:
  struct Result
  {
    bool stepDetected = false; // window was cut back to follow a tempo jump
    bool gapDetected = false;  // clock stream resumed after a pause; window reset
    bool suspect = false;      // interval deviates; jump or jitter not yet known
    bool rampDetected = false; // steady drift; window shortened to follow it
  };

  explicit TempoTracker(std::size_t window = 24, double stepThreshold = 0.04)
    : mWindow(window < 3 ? 3 : window)
    , mStepThreshold(stepThreshold)
  {
  }

  void reset()
  {
    mHavePrevInterval = false; // learned jitter is kept
    mHavePrevD2 = false;
    mPoints.clear();
    mSuspect = 0;
    mTrendCount = 0;
    mRampMode = false;
    mSteady = 0;
    mNextIndex = 0;
    mValid = false;
  }

  // tSec: clock timestamp in seconds (any monotonic origin).
  Result add(double tSec)
  {
    Result r;
    if (!mPoints.empty())
    {
      const double interval = tSec - mPoints.back().t;
      learnJitter(interval);
      if (mValid)
      {
        // A pause in the clock stream (or a backwards timestamp) invalidates
        // the fit entirely.
        // (A big slow-down is a tempo step, not a pause: only a long silence counts.)
        if (interval <= 0.0 || interval > std::max(4.0 * mPeriod, 0.15))
        {
          reset();
          r.gapDetected = true;
        }
        else if (std::fabs(interval - mPeriod) > stepTolerance())
        {
          const double dev = interval - mPeriod;
          // With a clean clock (deviation far outside the measured jitter) a
          // deviant interval IS a tempo change: follow it on this clock. With a
          // jittery clock, wait for a second deviation in the same direction;
          // one late clock gives +x then -x, which is jitter.
          // Only trust "clean" once the jitter has actually been measured.
          const bool clean = mD3Count >= 12 && std::fabs(dev) > 20.0 * intervalJitter();
          const bool sameDir = mSuspect > 0 && ((dev > 0) == (mSuspectDev > 0));
          if (clean || sameDir)
          {
            // Keep only the newest point (clean) or the two newest (confirmed
            // pair); with this one that leaves only new-tempo intervals.
            const Point last = mPoints.back();
            const Point prev = mPoints[mPoints.size() - 2];
            mPoints.clear();
            if (!clean) mPoints.push_back(prev);
            mPoints.push_back(last);
            mSuspect = 0;
            mTrendCount = 0;
            r.stepDetected = true;
          }
          else
          {
            mSuspect = 1;
            mSuspectDev = dev;
            r.suspect = true;
          }
        }
        else
        {
          mSuspect = 0;
          const double d = interval - mPeriod;
          // Ramp: intervals drifting the same way, a little each clock, while
          // the window still averages the old tempo. Three in a row past a
          // tight threshold shrink the window to the newest intervals.
          if (std::fabs(d) > trendTolerance())
          {
            const int sign = d > 0 ? 1 : -1;
            mTrendCount = (sign == mTrendSign) ? mTrendCount + 1 : 1;
            mTrendSign = sign;
            if (mTrendCount >= 3 && !mRampMode)
            {
              // Stay on a short window until the tempo settles again.
              mRampMode = true;
              mSteady = 0;
              while (mPoints.size() > rampWindow() - 1) mPoints.pop_front();
              r.rampDetected = true;
            }
          }
          else
          {
            mTrendCount = 0;
          }
          // The ramp is over once the interval itself stops changing.
          if (mRampMode)
          {
            const double change = std::fabs(interval - mPrevIntervalForRamp);
            mSteady = change <= std::max(0.001 * mPeriod, 4.0 * intervalJitter()) ? mSteady + 1 : 0;
            if (mSteady >= 6) mRampMode = false;
          }
        }
      }
      else if (interval <= 0.0 || interval > 1.0)
      {
        // Below 2.5 BPM or non-monotonic: not a usable clock stream.
        reset();
        r.gapDetected = true;
      }
    }

    if (!mPoints.empty()) mPrevIntervalForRamp = tSec - mPoints.back().t;
    mPoints.push_back({mNextIndex++, tSec});
    while (mPoints.size() > (mRampMode ? rampWindow() : mWindow)) mPoints.pop_front();
    fit();
    return r;
  }

  bool valid() const { return mValid; }
  double periodSec() const { return mPeriod; }
  double bpm() const { return mValid ? 60.0 / (mPeriod * 24.0) : 0.0; }
  std::size_t size() const { return mPoints.size(); }

  // De-jittered timestamp of the newest clock (seconds).
  double fittedLatest() const
  {
    if (!mValid) return mPoints.empty() ? 0.0 : mPoints.back().t;
    return mIntercept + mSlope * double(mPoints.back().i);
  }

  // Interval jitter (standard deviation, seconds), learned over time and kept
  // across window resets.
  double intervalJitter() const { return std::sqrt(mD3Var / 10.0); }

  // Deviation from the fitted period that counts as a tempo jump candidate:
  // the configured fraction of the period, but never inside the jitter band.
  double stepTolerance() const
  {
    return std::max(mStepThreshold * mPeriod, 3.0 * intervalJitter());
  }

  // Window used while a ramp is in progress: newest intervals only. A clean
  // clock can use 3 points; a jittery one needs more to average.
  std::size_t rampWindow() const
  {
    return std::min(mWindow, intervalJitter() < 0.002 * mPeriod ? std::size_t(3) : std::size_t(8));
  }

  bool inRamp() const { return mRampMode; }

  // Tempo to publish for the coming interval. Outside a ramp that is the fitted
  // tempo; inside a ramp the newest interval is extrapolated by its latest
  // change, since the fit always trails a glide by about half an interval.
  double bpmForNext() const
  {
    if (!mValid) return 0.0;
    if (mRampMode && mHavePrevD2)
    {
      const double next = mPrevInterval + mPrevD2;
      if (next > 0.0) return 60.0 / (next * 24.0);
    }
    return bpm();
  }

  // Drift per interval that counts toward ramp detection.
  double trendTolerance() const
  {
    return std::max(0.005 * mPeriod, 8.0 * intervalJitter());
  }

  // Standard errors of the current estimate (0 when not valid).
  double bpmStdErr() const { return mValid ? bpm() * mSlopeSe / mSlope : 0.0; }
  double fittedLatestStdErr() const { return mValid ? mEndSe : 0.0; }

  // Raw timestamp of the newest clock.
  double latest() const { return mPoints.empty() ? 0.0 : mPoints.back().t; }

  // RMS residual of the fit, seconds (jitter indicator).
  double residualRms() const { return mResidualRms; }

private:
  struct Point
  {
    long long i;
    double t;
  };

  // Jitter from the third difference of timestamps (change of the change of
  // the interval). That is 0 for a steady tempo AND for a linear ramp, so it
  // measures timestamp noise only: for independent noise,
  // var(d3) = 20 var(t) = 10 var(interval). Samples are clipped so a single
  // tempo jump barely moves the estimate.
  void learnJitter(double interval)
  {
    if (interval <= 0.0 || interval > 1.0)
    {
      mHavePrevInterval = false;
      mHavePrevD2 = false;
      return;
    }
    if (mHavePrevInterval)
    {
      const double d2 = interval - mPrevInterval;
      if (mHavePrevD2)
      {
        // Plain average while warming up (unclipped for the first few), then a
        // clipped EWMA.
        ++mD3Count;
        double d3 = std::fabs(d2 - mPrevD2);
        if (mD3Count > 4) d3 = std::min(d3, std::max(4.0 * std::sqrt(mD3Var), 0.0001));
        const double a = std::max(0.05, 1.0 / double(mD3Count));
        mD3Var = (1.0 - a) * mD3Var + a * d3 * d3;
      }
      mPrevD2 = d2;
      mHavePrevD2 = true;
    }
    mPrevInterval = interval;
    mHavePrevInterval = true;
  }

  void fit()
  {
    const std::size_t n = mPoints.size();
    if (n < 2)
    {
      mValid = false;
      return;
    }
    // Centre both axes on the first point for numerical stability.
    const double i0 = double(mPoints.front().i);
    const double t0 = mPoints.front().t;
    double sx = 0, sy = 0, sxx = 0, sxy = 0;
    for (const auto& p : mPoints)
    {
      const double x = double(p.i) - i0, y = p.t - t0;
      sx += x;
      sy += y;
      sxx += x * x;
      sxy += x * y;
    }
    const double dn = double(n);
    const double denom = dn * sxx - sx * sx;
    if (denom <= 0.0)
    {
      mValid = false;
      return;
    }
    const double slope = (dn * sxy - sx * sy) / denom;
    if (!(slope > 0.0))
    {
      mValid = false;
      return;
    }
    const double interceptRel = (sy - slope * sx) / dn;
    mSlope = slope;
    mPeriod = slope;
    mIntercept = t0 + interceptRel - slope * i0;

    double ss = 0;
    for (const auto& p : mPoints)
    {
      const double e = p.t - (mIntercept + mSlope * double(p.i));
      ss += e * e;
    }
    mResidualRms = std::sqrt(ss / dn);
    // Standard errors of slope and of the fitted newest point. With fewer than
    // 3 points the residual is 0 by construction, so fall back to the learned
    // timestamp jitter (interval jitter / sqrt 2).
    const double sxxC = sxx - sx * sx / dn;
    double sigma = n > 2 ? std::sqrt(ss / (dn - 2.0)) : 0.0;
    sigma = std::max(sigma, intervalJitter() / std::sqrt(2.0));
    mSlopeSe = sigma / std::sqrt(sxxC);
    const double xLast = double(mPoints.back().i) - i0;
    mEndSe = sigma * std::sqrt(1.0 / dn + (xLast - sx / dn) * (xLast - sx / dn) / sxxC);
    mValid = true;
  }

  std::size_t mWindow;
  double mStepThreshold;
  std::deque<Point> mPoints;
  long long mNextIndex = 0;
  int mSuspect = 0;
  double mSuspectDev = 0;
  int mTrendCount = 0;
  int mTrendSign = 0;
  bool mRampMode = false;
  double mPrevIntervalForRamp = 0;
  int mSteady = 0;
  double mD3Var = 0;          // EWMA of squared third difference of timestamps
  long long mD3Count = 0;
  double mPrevInterval = 0;
  bool mHavePrevInterval = false;
  double mPrevD2 = 0;
  bool mHavePrevD2 = false;
  double mSlopeSe = 0, mEndSe = 0;
  bool mValid = false;
  double mSlope = 0, mIntercept = 0, mPeriod = 0, mResidualRms = 0;
};

} // namespace clocklink
