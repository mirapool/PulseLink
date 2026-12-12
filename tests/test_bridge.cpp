// Bridge transport tests, replaying patterns seen with `clocklink --monitor`
// against DP. Link is created but not enabled, so nothing reaches the network.
//
// DP 12.0.2 (captured 2026-12-12, 110 BPM, IAC bus):
//   - while stopped: SPP of the current position every 750 ms
//   - while playing: Stop + SPP + Continue in one burst, stamped up to ~43 ms
//     in the past, with the SPP at the position DP is already at; the clocks
//     after it are re-sends of clocks already received (identical timestamps),
//     one more copy after each relocate.

#include "Bridge.hpp"
#include "Log.hpp"
#include "MidiInput.hpp"

#include <mach/mach_time.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <vector>

using namespace clocklink;

namespace
{

int gFailures = 0;

#define CHECK(cond, ...)                                                                           \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      ++gFailures;                                                                                 \
      std::printf("FAIL %s:%d: ", __FILE__, __LINE__);                                             \
      std::printf(__VA_ARGS__);                                                                    \
      std::printf("\n");                                                                           \
    }                                                                                              \
  } while (0)

uint64_t msToTicks(double ms)
{
  const auto& tb = timebase();
  return uint64_t(std::llround(ms * 1e6 * double(tb.denom) / double(tb.numer)));
}

struct Msg
{
  double rxMs; // receive time
  double tsMs; // timestamp
  uint8_t status;
  int value = 0; // SPP sixteenths
};

class Sim
{
public:
  explicit Sim(Bridge& b) : mBridge(b), mBase(mach_absolute_time() + msToTicks(1000.0)) {}

  uint64_t ticks(double ms) const { return mBase + msToTicks(ms); }

  // Deliver messages in receive order, running the 1 ms watchdog in between.
  void run(std::vector<Msg> msgs, double untilMs)
  {
    std::stable_sort(msgs.begin(), msgs.end(),
                     [](const Msg& a, const Msg& b) { return a.rxMs < b.rxMs; });
    std::size_t i = 0;
    for (; mNowMs <= untilMs; mNowMs += 1.0)
    {
      while (i < msgs.size() && msgs[i].rxMs <= mNowMs)
      {
        const Msg& m = msgs[i++];
        MidiEvent ev;
        ev.status = m.status;
        ev.timestamp = ticks(m.tsMs);
        ev.received = ticks(m.rxMs);
        if (m.status == 0xF2)
        {
          ev.data1 = uint8_t(m.value & 0x7F);
          ev.data2 = uint8_t((m.value >> 7) & 0x7F);
        }
        mBridge.onEvent(ev);
        if (onDelivered) onDelivered(m);
      }
      mBridge.watchdog(ticks(mNowMs));
    }
  }

  double beatAt(double ms)
  {
    auto s = mBridge.link().captureAppSessionState();
    return s.beatAtTime(mBridge.link().clock().ticksToMicros(ticks(ms)), 4.0);
  }
  bool playing() { return mBridge.link().captureAppSessionState().isPlaying(); }

  std::function<void(const Msg&)> onDelivered;
  double mNowMs = 0.0;

private:
  Bridge& mBridge;
  uint64_t mBase;
};

constexpr double kI = 60000.0 / (110.0 * 24.0); // 22.727 ms at 110 BPM

BridgeConfig testConfig()
{
  BridgeConfig c;
  c.enableLink = false;
  return c;
}

// DP 12 playing from bar 1 with a relocate every 750 ms, as captured.
void testDp12RelocateLoop()
{
  std::printf("-- DP 12: Stop+SPP+Continue every 750 ms with re-sent clocks\n");
  Bridge b(testConfig());
  Sim sim(b);
  std::vector<Msg> m;

  // Stopped: SPP 0 repeated every 750 ms.
  for (double t = -3000.0; t < -100.0; t += 750.0) m.push_back({t, t, 0xF2, 0});

  const double playMs = 4000.0;
  const int nClocks = int(playMs / kI);
  m.push_back({0.0, 0.0, 0xFB});
  int copies = 1;
  double nextRelocate = 530.0; // first relocate 530 ms in, as captured
  int resendFrom = nClocks;    // clock index from which clocks are re-sent
  for (int k = 0; k < nClocks; ++k)
  {
    const double t = k * kI;
    if (t > nextRelocate && k % 6 == 0)
    {
      // As captured: Stop stamped between clocks k-1 and k, SPP at clock k (a
      // 16th), burst received ~43 ms late, then clocks re-sent from k.
      const double stopTs = t - 0.7 * kI;
      const int sixteenths = k / 6;
      const double rx = stopTs + 42.8;
      m.push_back({rx, stopTs, 0xFC});
      m.push_back({rx, stopTs, 0xF2, sixteenths});
      m.push_back({rx, stopTs, 0xFB});
      resendFrom = sixteenths * 6;
      // Clocks DP already sent from that position come again after the burst.
      for (int j = resendFrom; j <= k + 1; ++j)
        if (j * kI < rx) m.push_back({rx + 0.05, j * kI, 0xF8});
      ++copies;
      nextRelocate += 750.0;
    }
    for (int c = 0; c < copies; ++c) m.push_back({t + 0.06 + 0.01 * c, t, 0xF8});
  }
  // Real stop at the end: Stop + SPP, no Continue.
  const double endMs = nClocks * kI;
  const int endSix = int(std::floor((nClocks - 1) / 6.0));
  m.push_back({endMs + 1.0, endMs, 0xFC});
  m.push_back({endMs + 1.0, endMs, 0xF2, endSix});

  int stops = 0;
  bool wasPlaying = false;
  double worstErrMs = 0.0;
  sim.onDelivered = [&](const Msg& msg) {
    const bool p = sim.playing();
    if (wasPlaying && !p) ++stops;
    wasPlaying = p;
    if (msg.status == 0xF8 && msg.tsMs > kI && msg.tsMs < endMs - kI && p)
    {
      const double k = std::round(msg.tsMs / kI);
      const double errMs = (sim.beatAt(msg.tsMs) - k / 24.0) * 60000.0 / 110.0;
      worstErrMs = std::max(worstErrMs, std::fabs(errMs));
    }
  };
  sim.run(m, endMs + 50.0);
  if (wasPlaying && !sim.playing()) ++stops; // the held Stop is applied by the watchdog

  std::printf("   copies per clock at the end: %d, Link stops: %d, worst phase error %.3f ms\n",
              copies, stops, worstErrMs);
  CHECK(copies >= 5, "scenario should build up duplicates (got %d)", copies);
  CHECK(stops == 1, "Link should stop exactly once, at the real Stop (got %d)", stops);
  CHECK(worstErrMs < 1.0, "phase error %.3f ms", worstErrMs);
  CHECK(!sim.playing(), "Link should be stopped after the real Stop");
}

// A real locate while playing (DP sends the same burst with a different SPP).
void testLocateWhilePlaying()
{
  std::printf("-- locate while playing: Stop + SPP(bar 9) + Continue\n");
  Bridge b(testConfig());
  Sim sim(b);
  std::vector<Msg> m;
  m.push_back({0.0, 0.0, 0xFB});
  for (int k = 0; k < 60; ++k) m.push_back({k * kI + 0.06, k * kI, 0xF8});
  const double jumpTs = 60 * kI;
  m.push_back({jumpTs, jumpTs, 0xFC});
  m.push_back({jumpTs, jumpTs, 0xF2, 128}); // bar 9 = beat 32
  m.push_back({jumpTs, jumpTs, 0xFB});
  const double firstNew = jumpTs + 40.0;
  for (int k = 0; k < 48; ++k) m.push_back({firstNew + k * kI + 0.06, firstNew + k * kI, 0xF8});

  int stops = 0;
  bool wasPlaying = false;
  sim.onDelivered = [&](const Msg&) {
    const bool p = sim.playing();
    if (wasPlaying && !p) ++stops;
    wasPlaying = p;
  };
  sim.run(m, firstNew + 48 * kI);
  const double beat = sim.beatAt(firstNew + 24 * kI);
  std::printf("   beat one quarter after the locate: %.4f (expect 33.0), Link stops: %d\n", beat,
              stops);
  CHECK(std::fabs(beat - 33.0) < 0.02, "beat %.4f", beat);
  CHECK(stops == 0, "Link should not stop on a locate while playing (got %d)", stops);
}

// DP 11 style: Continue, play, Stop alone. Link must stop at the Stop's timestamp.
void testPlainStop()
{
  std::printf("-- plain Stop\n");
  Bridge b(testConfig());
  Sim sim(b);
  std::vector<Msg> m;
  m.push_back({0.0, 0.0, 0xF2, 16});
  m.push_back({1.0, 1.0, 0xFB});
  for (int k = 0; k < 48; ++k) m.push_back({40.0 + k * kI + 0.06, 40.0 + k * kI, 0xF8});
  const double stopMs = 40.0 + 48 * kI;
  m.push_back({stopMs + 0.1, stopMs, 0xFC});
  bool stoppedTooEarly = false;
  sim.onDelivered = [&](const Msg& msg) {
    if (msg.status == 0xF8 && !sim.playing()) stoppedTooEarly = true;
  };
  sim.run(m, stopMs + 3.0);
  CHECK(sim.playing(), "Stop should be held for the settle time");
  sim.run({}, stopMs + 10.0);
  CHECK(!sim.playing(), "Link should be stopped after the settle time");
  CHECK(!stoppedTooEarly, "Link stopped while clocks were running");
  auto s = b.link().captureAppSessionState();
  const double stopAtMs =
    double((s.timeForIsPlaying() - b.link().clock().ticksToMicros(sim.ticks(0.0))).count()) / 1000.0;
  std::printf("   Link stop time %.3f ms (Stop stamped %.3f ms)\n", stopAtMs, stopMs);
  CHECK(std::fabs(stopAtMs - stopMs) < 0.01, "stop time %.3f vs %.3f", stopAtMs, stopMs);
}

} // namespace

int main()
{
  logLevel() = Level::Warn;
  testDp12RelocateLoop();
  testLocateWhilePlaying();
  testPlainStop();
  std::printf(gFailures ? "%d FAILURE(S)\n" : "all bridge tests passed\n", gFailures);
  return gFailures ? 1 : 0;
}
