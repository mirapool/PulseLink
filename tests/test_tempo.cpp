// Unit test for TempoTracker: steady tempo, jitter, step change, ramp, gaps.
#include "TempoTracker.hpp"

#include <cmath>
#include <cstdio>
#include <random>

using clocklink::TempoTracker;

static int failures = 0;
#define CHECK(cond, ...)                                                                           \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      std::printf("FAIL %s:%d: ", __FILE__, __LINE__);                                             \
      std::printf(__VA_ARGS__);                                                                    \
      std::printf("\n");                                                                           \
      ++failures;                                                                                  \
    }                                                                                              \
  } while (0)

static double period(double bpm) { return 60.0 / bpm / 24.0; }

int main()
{
  // Steady 120 BPM, exact timestamps.
  {
    TempoTracker tr;
    double t = 100.0;
    for (int i = 0; i < 100; ++i, t += period(120)) tr.add(t);
    CHECK(std::fabs(tr.bpm() - 120.0) < 1e-6, "steady bpm %.9f", tr.bpm());
  }

  // 120 BPM with +/-1 ms uniform jitter: estimate within 0.5 BPM, fitted
  // time much closer to the true grid than the raw timestamps.
  {
    TempoTracker tr(48); // default step threshold: must adapt to the jitter
    std::mt19937 rng(1);
    std::uniform_real_distribution<double> j(-0.001, 0.001);
    double maxFitErr = 0;
    int falseSteps = 0;
    for (int i = 0; i < 480; ++i)
    {
      const double truth = 10.0 + i * period(120);
      if (tr.add(truth + j(rng)).stepDetected && i > 48) ++falseSteps;
      if (i > 48) maxFitErr = std::max(maxFitErr, std::fabs(tr.fittedLatest() - truth));
    }
    CHECK(std::fabs(tr.bpm() - 120.0) < 0.5, "jitter bpm %.4f", tr.bpm());
    CHECK(maxFitErr < 0.0006, "fitted time error %.6f s", maxFitErr);
    CHECK(falseSteps == 0, "%d false tempo jumps under jitter", falseSteps);
  }

  // Step 120 -> 90: snaps within 3 clocks.
  {
    TempoTracker tr;
    double t = 0;
    for (int i = 0; i < 48; ++i, t += period(120)) tr.add(t);
    int clocksToSettle = -1;
    for (int i = 0; i < 48; ++i, t += period(90))
    {
      tr.add(t);
      if (clocksToSettle < 0 && std::fabs(tr.bpm() - 90.0) < 0.01) clocksToSettle = i + 1;
    }
    CHECK(clocksToSettle > 0 && clocksToSettle <= 3, "step settle %d clocks", clocksToSettle);
    CHECK(std::fabs(tr.bpm() - 90.0) < 1e-6, "step final %.6f", tr.bpm());
  }

  // Step 90 -> 160 (upward).
  {
    TempoTracker tr;
    double t = 0;
    for (int i = 0; i < 48; ++i, t += period(90)) tr.add(t);
    for (int i = 0; i < 3; ++i, t += period(160)) tr.add(t);
    CHECK(std::fabs(tr.bpm() - 160.0) < 0.01, "upward step %.4f", tr.bpm());
  }

  // Single late clock on a slightly jittery stream must not count as a jump.
  {
    TempoTracker tr;
    std::mt19937 rng(3);
    std::uniform_real_distribution<double> j(-0.0003, 0.0003);
    double t = 0;
    for (int i = 0; i < 96; ++i, t += period(120)) tr.add(t + j(rng));
    auto r = tr.add(t + 0.004); // one clock 4 ms late
    t += period(120);
    auto r2 = tr.add(t + j(rng));
    CHECK(!r.stepDetected && !r2.stepDetected, "outlier treated as step");
    CHECK(std::fabs(tr.bpm() - 120.0) < 2.0, "outlier bpm %.3f", tr.bpm());
  }

  // Clean clock (DP-like): a step is followed on the FIRST changed clock, never held.
  {
    TempoTracker tr;
    double t = 0;
    for (int i = 0; i <= 48; ++i) { tr.add(t); t += period(104); }
    t -= period(104);
    t += period(125);
    auto r = tr.add(t);
    CHECK(r.stepDetected && !r.suspect, "clean step not followed immediately");
    CHECK(std::fabs(tr.bpm() - 125.0) < 0.01, "clean step bpm %.4f", tr.bpm());
  }

  // Steep ramp 92 -> 60 over 8 clocks (clean): every clock followed, none held,
  // estimate within 2 BPM of the latest interval's tempo throughout.
  {
    TempoTracker tr;
    double t = 0;
    for (int i = 0; i <= 48; ++i) { tr.add(t); t += period(92); }
    t -= period(92);
    double worst = 0;
    int held = 0;
    for (int i = 1; i <= 8; ++i)
    {
      const double bpm = 92.0 - 32.0 * i / 8.0;
      t += period(bpm);
      auto r = tr.add(t);
      if (r.suspect) ++held;
      worst = std::max(worst, std::fabs(tr.bpm() - bpm));
    }
    CHECK(held == 0, "steep ramp: %d clocks held", held);
    CHECK(worst < 2.0, "steep ramp worst %.3f BPM", worst);
  }

  // Slow ramp 125 -> 92 over 36 clocks (each step < 4%): ramp detection keeps
  // the estimate close instead of lagging half a window.
  {
    TempoTracker tr;
    double t = 0;
    for (int i = 0; i <= 48; ++i) { tr.add(t); t += period(125); }
    t -= period(125);
    double worst = 0;
    for (int i = 1; i <= 36; ++i)
    {
      const double bpm = 125.0 - 33.0 * i / 36.0;
      t += period(bpm);
      tr.add(t);
      if (i > 4) worst = std::max(worst, std::fabs(tr.bpm() - bpm));
    }
    CHECK(worst < 1.5, "slow ramp worst %.3f BPM", worst);
  }

  // Ramp 100 -> 140 over 8 beats: tracks within 1.5 BPM of the instantaneous tempo.
  {
    TempoTracker tr(12);
    double t = 0, bpm = 100;
    double worst = 0;
    for (int i = 0; i < 24 * 8; ++i)
    {
      bpm = 100 + 40.0 * i / (24 * 8);
      t += period(bpm);
      tr.add(t);
      if (i > 24) worst = std::max(worst, std::fabs(tr.bpm() - bpm));
    }
    CHECK(worst < 1.5, "ramp worst err %.3f", worst);
  }

  // Jittery stream still catches a large jump (120 -> 80) within a beat.
  {
    TempoTracker tr(24);
    std::mt19937 rng(7);
    std::uniform_real_distribution<double> j(-0.001, 0.001);
    double t = 0;
    for (int i = 0; i < 240; ++i, t += period(120)) tr.add(t + j(rng));
    int settle = -1;
    for (int i = 0; i < 48; ++i, t += period(80))
    {
      tr.add(t + j(rng));
      if (settle < 0 && std::fabs(tr.bpm() - 80.0) < 2.0) settle = i + 1;
    }
    CHECK(settle > 0 && settle <= 24, "jittery step settle %d", settle);
  }

  // Gap resets.
  {
    TempoTracker tr;
    double t = 0;
    for (int i = 0; i < 48; ++i, t += period(120)) tr.add(t);
    auto r = tr.add(t + 1.0);
    CHECK(r.gapDetected && !tr.valid(), "gap not detected");
    tr.add(t + 1.0 + period(120));
    CHECK(tr.valid() && std::fabs(tr.bpm() - 120) < 1e-6, "after gap %.4f", tr.bpm());
  }

  std::printf(failures ? "%d failure(s)\n" : "all tempo tests passed\n", failures);
  return failures ? 1 : 0;
}
