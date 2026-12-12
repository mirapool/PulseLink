// clocklink: MIDI clock (CoreMIDI) -> Ableton Link bridge for macOS.
//
//   clocklink --list                      list MIDI sources
//   clocklink --monitor [--port Pulse]    log transport/clock messages
//   clocklink --watch                     join Link and print what the session does
//   clocklink [--port Pulse] ...          run the bridge

#include "Bridge.hpp"
#include "Log.hpp"
#include "MidiInput.hpp"
#include "Monitor.hpp"

#include <ableton/Link.hpp>

#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>

#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

using namespace clocklink;

namespace
{

struct Options
{
  enum class Mode { Bridge, Monitor, Watch, List } mode = Mode::Bridge;
  std::string port = "Pulse";
  double quantum = 4.0;
  double offsetMs = 0.0;
  double timeoutMs = 250.0;
  double phaseTolMs = 1.0;
  int window = 24;
  int monitorClocks = 4;
  bool allClocks = false;
  bool startOnFirstClock = true;
  bool overdueHold = false;
  bool playOnBeat = false;
  bool pauseResume = true;
  Level level = Level::Info;
};

void usage()
{
  std::printf(
    "clocklink - MIDI clock to Ableton Link bridge\n\n"
    "Usage: clocklink [mode] [options]\n\n"
    "Modes:\n"
    "  (default)              run the bridge\n"
    "  --monitor              log realtime/transport messages on the port, then exit with Ctrl-C\n"
    "  --watch                join Link and print tempo/beat/transport (no MIDI)\n"
    "  --list                 list MIDI sources and exit\n\n"
    "Options:\n"
    "  --port NAME            MIDI source name or display name (default \"Pulse\")\n"
    "  --quantum N            beats per bar for Link phase (default 4)\n"
    "  --offset-ms MS         shift Link timing; + = Pulse later, - = earlier (default 0)\n"
    "  --log-level LEVEL      error|warn|info|debug|trace (default info)\n"
    "  --timeout-ms MS        stop Link when clock is silent this long while playing (default 250)\n"
    "  --phase-tolerance-ms MS  re-force beat mapping above this error (default 1.0)\n"
    "  --window N             clocks in the tempo regression window (default 24)\n"
    "  --pause-resume on|off  on (default): when the clock restarts after a clock-timeout\n"
    "                         stop (DP pause), Link resumes; off: Link waits for Continue\n"
    "  --play-on-beat on|off  off (default): Link plays from the first clock; on: when play\n"
    "                         starts mid-beat, Link's start time is the next whole beat\n"
    "  --overdue-hold on|off  off (default); on: when a clock is overdue, hold Link at the\n"
    "                         next tick by lowering its tempo (upsets the Soundbrenner app\n"
    "                         on a DP pause)\n"
    "  --start-on WHEN        first-clock (default): Link starts at the first clock after\n"
    "                         Start/Continue; message: at the message, corrected on first clock\n"
    "  --monitor-clocks N     monitor: clocks printed individually after each transport msg (default 4)\n"
    "  --all-clocks           monitor: print every clock\n"
    "  -h, --help\n");
}

bool parse(int argc, char** argv, Options& o)
{
  for (int i = 1; i < argc; ++i)
  {
    std::string a = argv[i];
    std::string val;
    // accept --flag=value as well as --flag value
    const auto eq = a.find('=');
    bool hasEq = false;
    if (a.rfind("--", 0) == 0 && eq != std::string::npos)
    {
      val = a.substr(eq + 1);
      a = a.substr(0, eq);
      hasEq = true;
    }
    auto next = [&](const char* what) -> const char* {
      if (hasEq) return val.c_str();
      if (i + 1 >= argc)
      {
        std::fprintf(stderr, "missing value for %s\n", what);
        std::exit(2);
      }
      return argv[++i];
    };
    auto num = [&](const char* what) {
      const char* s = next(what);
      char* end = nullptr;
      const double v = std::strtod(s, &end);
      if (!end || *end != '\0' || !std::isfinite(v))
      {
        std::fprintf(stderr, "bad number for %s: %s\n", what, s);
        std::exit(2);
      }
      return v;
    };

    if (a == "-h" || a == "--help") { usage(); std::exit(0); }
    else if (a == "--monitor") o.mode = Options::Mode::Monitor;
    else if (a == "--watch") o.mode = Options::Mode::Watch;
    else if (a == "--list") o.mode = Options::Mode::List;
    else if (a == "--port") o.port = next("--port");
    else if (a == "--quantum") o.quantum = num("--quantum");
    else if (a == "--offset-ms") o.offsetMs = num("--offset-ms");
    else if (a == "--timeout-ms") o.timeoutMs = num("--timeout-ms");
    else if (a == "--phase-tolerance-ms") o.phaseTolMs = num("--phase-tolerance-ms");
    else if (a == "--window") o.window = int(num("--window"));
    else if (a == "--monitor-clocks") o.monitorClocks = int(num("--monitor-clocks"));
    else if (a == "--all-clocks") o.allClocks = true;
    else if (a == "--pause-resume")
    {
      const std::string w = next("--pause-resume");
      if (w == "on") o.pauseResume = true;
      else if (w == "off") o.pauseResume = false;
      else { std::fprintf(stderr, "--pause-resume must be on or off\n"); return false; }
    }
    else if (a == "--play-on-beat")
    {
      const std::string w = next("--play-on-beat");
      if (w == "on") o.playOnBeat = true;
      else if (w == "off") o.playOnBeat = false;
      else { std::fprintf(stderr, "--play-on-beat must be on or off\n"); return false; }
    }
    else if (a == "--overdue-hold")
    {
      const std::string w = next("--overdue-hold");
      if (w == "on") o.overdueHold = true;
      else if (w == "off") o.overdueHold = false;
      else { std::fprintf(stderr, "--overdue-hold must be on or off\n"); return false; }
    }
    else if (a == "--start-on")
    {
      const std::string w = next("--start-on");
      if (w == "first-clock") o.startOnFirstClock = true;
      else if (w == "message") o.startOnFirstClock = false;
      else { std::fprintf(stderr, "--start-on must be first-clock or message\n"); return false; }
    }
    else if (a == "--log-level")
    {
      const char* s = next("--log-level");
      if (!parseLevel(s, o.level))
      {
        std::fprintf(stderr, "bad log level: %s\n", s);
        return false;
      }
    }
    else
    {
      std::fprintf(stderr, "unknown argument: %s\n\n", argv[i]);
      usage();
      return false;
    }
  }
  if (o.quantum <= 0) { std::fprintf(stderr, "--quantum must be > 0\n"); return false; }
  if (o.timeoutMs < 20) { std::fprintf(stderr, "--timeout-ms must be >= 20\n"); return false; }
  if (o.window < 3) { std::fprintf(stderr, "--window must be >= 3\n"); return false; }
  if (o.phaseTolMs < 0) { std::fprintf(stderr, "--phase-tolerance-ms must be >= 0\n"); return false; }
  return true;
}

// Ctrl-C / SIGTERM stop the main run loop so destructors run (Link is told
// "stopped" before we leave the session).
void installSignalHandlers()
{
  for (int sig : {SIGINT, SIGTERM})
  {
    std::signal(sig, SIG_IGN);
    dispatch_source_t src =
      dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, sig, 0, dispatch_get_main_queue());
    dispatch_source_set_event_handler(src, ^{ CFRunLoopStop(CFRunLoopGetMain()); });
    dispatch_resume(src);
  }
}

dispatch_source_t startTimer(double periodMs, dispatch_queue_t q, void (^block)(void))
{
  dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, q);
  const uint64_t ns = uint64_t(periodMs * 1e6);
  dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, int64_t(ns)), ns, ns / 10);
  dispatch_source_set_event_handler(t, block);
  dispatch_resume(t);
  return t;
}

dispatch_queue_t highPriorityQueue(const char* label)
{
  dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(
    DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
  return dispatch_queue_create(label, attr);
}

void printSources()
{
  const auto sources = MidiInput::listSources();
  std::printf("MIDI sources (%zu):\n", sources.size());
  for (const auto& s : sources)
    std::printf("  name \"%s\"  display \"%s\"  id %d%s\n", s.name.c_str(),
                s.displayName.c_str(), s.uniqueId, s.offline ? "  (offline)" : "");
}

int runMonitor(const Options& o)
{
  printSources();
  auto monitor = std::make_shared<Monitor>(o.monitorClocks, o.allClocks, o.timeoutMs, o.quantum);
  std::printf(
    "\nMonitoring \"%s\". Times are ms since program start (host clock, from CoreMIDI "
    "timestamps).\n"
    "rx-ts = receive time minus message timestamp (negative = message was stamped in the "
    "future).\n"
    "Waiting for the port%s... Ctrl-C to quit.\n\n",
    o.port.c_str(), "");

  MidiInput input(
    o.port, [monitor](const MidiEvent& ev) { monitor->onEvent(ev); },
    [monitor](bool c, const SourceInfo& info) { monitor->onPort(c, info); });
  input.rescan();
  if (!input.isConnected())
    std::printf("Port \"%s\" not found yet; will connect when it appears.\n", o.port.c_str());

  dispatch_source_t timer = startTimer(20.0, highPriorityQueue("monitor.timer"), ^{
    monitor->tick(mach_absolute_time());
  });

  installSignalHandlers();
  CFRunLoopRun();
  dispatch_source_cancel(timer);
  std::printf("\nbye\n");
  return 0;
}

int runBridge(const Options& o)
{
  BridgeConfig cfg;
  cfg.quantum = o.quantum;
  cfg.offsetMs = o.offsetMs;
  cfg.timeoutMs = o.timeoutMs;
  cfg.phaseToleranceMs = o.phaseTolMs;
  cfg.tempoWindow = std::size_t(o.window);
  cfg.startOnFirstClock = o.startOnFirstClock;
  cfg.overdueHold = o.overdueHold;
  cfg.playOnBeat = o.playOnBeat;
  cfg.pauseResume = o.pauseResume;

  auto bridge = std::make_shared<Bridge>(cfg);
  MidiInput input(
    o.port, [bridge](const MidiEvent& ev) { bridge->onEvent(ev); },
    [bridge](bool c, const SourceInfo& info) { bridge->onPort(c, info); });
  input.rescan();
  if (!input.isConnected())
  {
    LOG_WARN("MIDI source \"%s\" not found; waiting for it (use --list to see sources)",
             o.port.c_str());
  }

  dispatch_source_t wd = startTimer(1.0, highPriorityQueue("bridge.watchdog"), ^{
    bridge->watchdog(mach_absolute_time());
  });

  installSignalHandlers();
  CFRunLoopRun();
  dispatch_source_cancel(wd);
  bridge->logStatus();
  return 0;
}

// Passive Link observer: prints every beat as Link sees it, plus transport
// changes. Useful for checking the bridge without the phone.
int runWatch(const Options& o)
{
  auto link = std::make_shared<ableton::Link>(120.0);
  link->enableStartStopSync(true);
  link->setNumPeersCallback([](std::size_t n) { LOG_INFO("Link peers: %zu", n); });
  link->enable(true);
  const double q = o.quantum;
  const auto originUs = link->clock().ticksToMicros(programStartTicks());

  LOG_INFO("watching Link (quantum %g). Beat times are ms since program start.", q);

  __block bool lastPlaying = false;
  __block double lastBeatFloor = -1e9;
  __block double lastTempo = 0;
  __block bool first = true;
  dispatch_source_t t = startTimer(2.0, highPriorityQueue("watch.timer"), ^{
    const auto now = link->clock().micros();
    const auto s = link->captureAppSessionState();
    const bool playing = s.isPlaying();
    if (first || playing != lastPlaying)
    {
      const double atMs = double((s.timeForIsPlaying() - originUs).count()) / 1000.0;
      const double beat = s.beatAtTime(s.timeForIsPlaying(), q);
      LOG_INFO("transport %s (effective at %.3f, beat %.3f, phase %.3f)",
               playing ? "PLAYING" : "STOPPED", atMs, beat, s.phaseAtTime(s.timeForIsPlaying(), q));
      lastPlaying = playing;
      first = false;
    }
    if (std::fabs(s.tempo() - lastTempo) > 0.005)
    {
      LOG_INFO("tempo %.3f BPM", s.tempo());
      lastTempo = s.tempo();
    }
    const double b = std::floor(s.beatAtTime(now, q));
    if (b != lastBeatFloor)
    {
      if (playing)
      {
        const double atMs = double((s.timeAtBeat(b, q) - originUs).count()) / 1000.0;
        const double phase = std::fmod(std::fmod(b, q) + q, q);
        LOG_INFO("beat %8.0f at %12.3f  phase %g%s", b, atMs, phase, phase == 0 ? "  <-- downbeat" : "");
      }
      lastBeatFloor = b;
    }
  });

  installSignalHandlers();
  CFRunLoopRun();
  dispatch_source_cancel(t);
  link->enable(false);
  return 0;
}

} // namespace

int main(int argc, char** argv)
{
  (void)programStartTicks(); // pin the time origin
  Options o;
  if (!parse(argc, argv, o)) return 2;
  logLevel() = o.level;
  std::setvbuf(stdout, nullptr, _IOLBF, 0);

  switch (o.mode)
  {
  case Options::Mode::List: printSources(); return 0;
  case Options::Mode::Monitor: return runMonitor(o);
  case Options::Mode::Watch: return runWatch(o);
  case Options::Mode::Bridge: return runBridge(o);
  }
  return 0;
}
