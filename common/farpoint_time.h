// Wall-clock timestamps for log lines (Linux and Windows): 2026-12-04T05:33:01.123-06:00, local time with
// its UTC offset, so lines from the host and from Farstation line up.
#pragma once

#include <chrono>
#include <cstdio>
#include <ctime>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fp {

inline std::tm local_tm(std::time_t t) {
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    return tm;
}

inline std::string wall_stamp(std::chrono::system_clock::time_point now = std::chrono::system_clock::now()) {
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    int ms = int(std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000);
    std::tm tm = local_tm(t);
#ifdef _WIN32
    TIME_ZONE_INFORMATION tz;
    DWORD r = GetTimeZoneInformation(&tz);
    long off = -60L * (tz.Bias + (r == TIME_ZONE_ID_DAYLIGHT ? tz.DaylightBias : r == TIME_ZONE_ID_STANDARD ? tz.StandardBias : 0));
#else
    long off = tm.tm_gmtoff;
#endif
    char b[48], z[16];
    std::strftime(b, sizeof b, "%Y-%m-%dT%H:%M:%S", &tm);
    long a = off < 0 ? -off : off;
    std::snprintf(z, sizeof z, "%c%02ld:%02ld", off < 0 ? '-' : '+', (a / 3600) % 100, (a / 60) % 60);
    char m[8];
    std::snprintf(m, sizeof m, ".%03d", ms);
    return std::string(b) + m + z;
}

// {"ts":"...", + the rest of a JSON object line; other lines unchanged.
inline std::string stamped(const std::string& line, const std::string& ts) {
    if (line.size() < 2 || line[0] != '{') return line;
    return "{\"ts\":\"" + ts + "\"," + line.substr(1);
}

}  // namespace fp
