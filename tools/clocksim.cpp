// clocksim: a virtual CoreMIDI source that plays a scripted transport/clock
// scenario, for testing clocklink without DP. It is NOT a model of DP's
// behaviour - use `clocklink --monitor` against DP to learn that.
//
//   clocksim [--name clocksim] [--gap-ms 0] [--ts-zero] [--jitter-ms 0]
//
// --gap-ms     delay between Start/Continue and the first clock
// --ts-zero    send packets with timestamp 0 (receiver falls back to receive time)
// --jitter-ms  random send-time jitter (only visible with --ts-zero)

#include <CoreMIDI/CoreMIDI.h>
#include <mach/mach_time.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

namespace
{

struct Ev
{
  double t; // seconds from scenario start
  std::vector<uint8_t> bytes;
  std::string label; // printed if non-empty
  bool tsZero = false; // send without timestamp (DP does this for Stop/SPP)
};

struct Script
{
  std::vector<Ev> evs;
  double t = 0.5;
  double gap = 0.0;

  void msg(std::vector<uint8_t> b, std::string label) { evs.push_back({t, std::move(b), std::move(label)}); }

  // n beats of clock at bpm; if playing, label each beat with its expected DP position.
  void clocks(double beats, double bpm, bool playing, double& pos)
  {
    const double period = 60.0 / bpm / 24.0;
    const int n = int(std::lround(beats * 24));
    for (int i = 0; i < n; ++i)
    {
      std::string label;
      if (playing && std::fmod(pos * 24.0, 24.0) < 1e-6)
      {
        char b[96];
        std::snprintf(b, sizeof b, "expect beat %.0f (bar %.0f beat %.0f) @ %.0f BPM", pos,
                      std::floor(pos / 4) + 1, std::fmod(pos, 4) + 1, bpm);
        label = b;
      }
      evs.push_back({t, {0xF8}, label});
      t += period;
      if (playing) pos += 1.0 / 24.0;
    }
  }
  void silence(double sec) { t += sec; }

  // Tempo glides linearly from bpm0 to bpm1 over n clocks (while playing).
  void ramp(int n, double bpm0, double bpm1, double& pos)
  {
    for (int i = 1; i <= n; ++i)
    {
      const double bpm = bpm0 + (bpm1 - bpm0) * i / n;
      evs.push_back({t, {0xF8}, ""});
      t += 60.0 / bpm / 24.0;
      pos += 1.0 / 24.0;
    }
    char b[96];
    std::snprintf(b, sizeof b, "ramp %.0f -> %.0f BPM over %d clocks done (beat %.3f)", bpm0, bpm1, n, pos);
    evs.push_back({t, {}, b});
  }

  void sppNow(double beats, std::string label)
  {
    const int v = int(std::ceil(beats * 4.0 - 1e-9)); // DP rounds up to the next 16th
    evs.push_back({t, {uint8_t(v & 0x7F), uint8_t(v >> 7)}, label, true});
    evs.back().bytes.insert(evs.back().bytes.begin(), 0xF2);
  }
  void stopNow(std::string label) { evs.push_back({t, {0xFC}, std::move(label), true}); }

  // Clocks DP has already scheduled keep coming after Stop (2-5 observed).
  void trailing(int n, double bpm)
  {
    for (int i = 0; i < n; ++i)
    {
      evs.push_back({t, {0xF8}, ""});
      t += 60.0 / bpm / 24.0;
    }
  }
};

} // namespace

int main(int argc, char** argv)
{
  std::string name = "clocksim";
  double gapMs = 0.0, jitterMs = 0.0;
  bool tsZero = false;
  bool dp = false;
  for (int i = 1; i < argc; ++i)
  {
    std::string a = argv[i];
    if (a == "--name" && i + 1 < argc) name = argv[++i];
    else if (a == "--gap-ms" && i + 1 < argc) gapMs = std::atof(argv[++i]);
    else if (a == "--jitter-ms" && i + 1 < argc) jitterMs = std::atof(argv[++i]);
    else if (a == "--ts-zero") tsZero = true;
    else if (a == "--dp") dp = true;
    else { std::fprintf(stderr, "usage: clocksim [--name N] [--gap-ms MS] [--ts-zero] [--jitter-ms MS]\n"); return 2; }
  }

  Script s;
  double pos = 0;
  const double gap = gapMs / 1000.0;

  if (dp)
  {
    // Pattern observed from DP 11 with `clocklink --monitor`: no Start, no clock
    // while stopped, SPP (no timestamp) on locate, Continue 30-134 ms before the
    // first clock, Stop + SPP without timestamps, then a few trailing clocks.
    s.sppNow(0, "SPP 0 (return to zero)");
    s.silence(0.5);
    s.msg({0xFB}, "CONTINUE from 0 (first clock 70 ms later)");
    s.silence(0.070);
    pos = 0;
    s.clocks(8, 150, true, pos);
    s.stopNow("STOP");
    s.sppNow(pos, "SPP after stop");
    s.trailing(3, 150);
    s.silence(1.0);
    s.msg({0xFB}, "CONTINUE at new tempo 110 (first clock 134 ms later)");
    s.silence(0.134);
    s.clocks(6, 110, true, pos);
    s.stopNow("STOP");
    s.sppNow(pos, "SPP after stop");
    s.trailing(2, 110);
    s.silence(0.8);
    s.sppNow(40, "LOCATE while stopped: SPP 160 = beat 40 (bar 11 beat 1)");
    s.silence(0.5);
    pos = 40;
    s.msg({0xFB}, "CONTINUE (first clock 40 ms later)");
    s.silence(0.040);
    // Mid-play tempo moves like the ones in the real DP run.
    s.clocks(2.625, 110, true, pos);
    s.evs.push_back({s.t, {}, "STEP 110 -> 125 mid-beat"});
    s.clocks(3.375, 125, true, pos);
    s.ramp(8, 125, 92, pos);    // steep: ~4% per clock
    s.clocks(2.0, 92, true, pos);
    // Inferred from the real DP run (150->120 gave +42 ms then -8.8 ms): the
    // clock interval at a tempo change is about old + new period.
    s.evs.push_back({s.t, {}, "STEP 92 -> 60 with DP-style long changeover interval"});
    s.silence(60.0 / 60.0 / 24.0);
    s.clocks(2.0, 60, true, pos);
    s.evs.push_back({s.t, {}, "STEP 60 -> 150 with DP-style long changeover interval"});
    s.silence(60.0 / 150.0 / 24.0);
    s.clocks(2.0, 150, true, pos);
    s.evs.push_back({s.t, {}, "STEP 150 -> 120 with DP-style long changeover interval"});
    s.silence(60.0 / 120.0 / 24.0);
    s.clocks(2.0, 120, true, pos);
    s.ramp(4, 120, 60, pos);
    s.ramp(48, 60, 100, pos);   // slow: ~1% per clock
    s.clocks(2.0, 100, true, pos);
    s.stopNow("STOP");
    s.sppNow(pos, "SPP after stop");
    s.trailing(3, 100);
  }
  else
  {
  // A: idle clock (DP stopped but sending clock - may or may not match DP)
  s.clocks(2, 120, false, pos);
  // B: start from the top, 2 bars
  s.msg({0xFA}, "START");
  s.silence(gap);
  pos = 0;
  s.clocks(8, 120, true, pos);
  // C: stop, idle
  s.msg({0xFC}, "STOP");
  s.clocks(2, 120, false, pos);
  // D: locate while stopped to beat 10 (bar 3 beat 3), continue, tempo jump 120 -> 90
  s.msg({0xF2, 40 & 0x7F, 40 >> 7}, "SPP 40 sixteenths = beat 10");
  s.clocks(1, 120, false, pos);
  pos = 10;
  s.msg({0xFB}, "CONTINUE");
  s.silence(gap);
  s.clocks(3, 120, true, pos);
  s.clocks(4, 90, true, pos);
  // E: stop, clock goes silent for 1 s
  s.msg({0xFC}, "STOP");
  s.silence(1.0);
  // F: clock back, continue without SPP (should resume at beat 17), then clock dies mid-play
  s.clocks(2, 90, false, pos);
  s.msg({0xFB}, "CONTINUE (no SPP)");
  s.silence(gap);
  s.clocks(4, 90, true, pos);
  s.evs.push_back({s.t, {}, "clock stops WITHOUT Stop message (DP pause: watchdog should fire)"});
  s.silence(0.6);
  // G: clock restarts with no Continue (DP resume from pause): bridge resumes
  s.evs.push_back({s.t, {}, "clock restarts WITHOUT Continue (DP resume): bridge should resume"});
  s.clocks(2, 90, true, pos);
  s.msg({0xFC}, "STOP (end)");
  }

  MIDIClientRef client = 0;
  MIDIEndpointRef src = 0;
  CFStringRef cfName = CFStringCreateWithCString(nullptr, name.c_str(), kCFStringEncodingUTF8);
  if (MIDIClientCreate(CFSTR("clocksim"), nullptr, nullptr, &client) != noErr ||
      MIDISourceCreate(client, cfName, &src) != noErr)
  {
    std::fprintf(stderr, "could not create virtual MIDI source\n");
    return 1;
  }
  std::printf("virtual source \"%s\" created; starting in 2 s (connect clocklink now)\n", name.c_str());
  std::fflush(stdout);

  mach_timebase_info_data_t tb;
  mach_timebase_info(&tb);
  auto secToTicks = [&](double sec) { return uint64_t(sec * 1e9 * tb.denom / tb.numer); };
  auto ticksToMs = [&](uint64_t t) { return double(t) * tb.numer / tb.denom / 1e6; };

  const uint64_t t0 = mach_absolute_time() + secToTicks(2.0);
  std::mt19937 rng(42);
  std::uniform_real_distribution<double> jit(0.0, jitterMs / 1000.0);

  for (const auto& e : s.evs)
  {
    const uint64_t when = t0 + secToTicks(e.t);
    mach_wait_until(when + (tsZero ? secToTicks(jit(rng)) : 0));
    if (!e.bytes.empty())
    {
      Byte buf[256];
      MIDIPacketList* pl = reinterpret_cast<MIDIPacketList*>(buf);
      MIDIPacket* p = MIDIPacketListInit(pl);
      p = MIDIPacketListAdd(pl, sizeof buf, p, (tsZero || e.tsZero) ? 0 : when, e.bytes.size(),
                            e.bytes.data());
      MIDIReceived(src, pl);
    }
    if (!e.label.empty())
    {
      // host time in absolute ms so it can be lined up with clocklink logs
      std::printf("[sim] host %.3f ms (t+%.3f s)  %s\n", ticksToMs(when), e.t, e.label.c_str());
      std::fflush(stdout);
    }
  }
  mach_wait_until(mach_absolute_time() + secToTicks(0.5));
  MIDIEndpointDispose(src);
  MIDIClientDispose(client);
  CFRelease(cfName);
  return 0;
}
