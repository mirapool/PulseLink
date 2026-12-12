// Minimal thread-safe logger. Every line is stamped with host time in ms
// since program start (same clock as CoreMIDI timestamps and Link).
#pragma once

#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>

#include <mach/mach_time.h>

namespace clocklink
{

enum class Level
{
  Error = 0,
  Warn = 1,
  Info = 2,
  Debug = 3,
  Trace = 4
};

inline Level& logLevel()
{
  static Level level = Level::Info;
  return level;
}

inline bool parseLevel(const std::string& s, Level& out)
{
  if (s == "error") out = Level::Error;
  else if (s == "warn") out = Level::Warn;
  else if (s == "info") out = Level::Info;
  else if (s == "debug") out = Level::Debug;
  else if (s == "trace") out = Level::Trace;
  else return false;
  return true;
}

// Host-time helpers (mach_absolute_time ticks <-> nanoseconds).
inline const mach_timebase_info_data_t& timebase()
{
  static mach_timebase_info_data_t tb = [] {
    mach_timebase_info_data_t t;
    mach_timebase_info(&t);
    return t;
  }();
  return tb;
}

inline double ticksToMs(uint64_t ticks)
{
  const auto& tb = timebase();
  return double(ticks) * tb.numer / tb.denom / 1e6;
}

inline uint64_t programStartTicks()
{
  static uint64_t t0 = mach_absolute_time();
  return t0;
}

// Milliseconds since program start for a host timestamp.
inline double relMs(uint64_t ticks)
{
  const uint64_t t0 = programStartTicks();
  return ticks >= t0 ? ticksToMs(ticks - t0) : -ticksToMs(t0 - ticks);
}

inline bool logEnabled(Level l)
{
  return static_cast<int>(l) <= static_cast<int>(logLevel());
}

inline void logf(Level l, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
inline void logf(Level l, const char* fmt, ...)
{
  if (!logEnabled(l)) return;
  static std::mutex m;
  static const char* tags[] = {"ERR ", "WARN", "INFO", "DBG ", "TRC "};
  char buf[1024];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  std::lock_guard<std::mutex> lock(m);
  std::fprintf(stdout, "%12.3f %s %s\n", relMs(mach_absolute_time()),
               tags[static_cast<int>(l)], buf);
  std::fflush(stdout);
}

#define LOG_ERROR(...) ::clocklink::logf(::clocklink::Level::Error, __VA_ARGS__)
#define LOG_WARN(...) ::clocklink::logf(::clocklink::Level::Warn, __VA_ARGS__)
#define LOG_INFO(...) ::clocklink::logf(::clocklink::Level::Info, __VA_ARGS__)
#define LOG_DEBUG(...) ::clocklink::logf(::clocklink::Level::Debug, __VA_ARGS__)
#define LOG_TRACE(...) ::clocklink::logf(::clocklink::Level::Trace, __VA_ARGS__)

} // namespace clocklink
