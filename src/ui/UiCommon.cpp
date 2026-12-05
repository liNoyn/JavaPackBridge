#include "ui/UiCommon.h"

#include "ll/api/io/Logger.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <format>
#include <mutex>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

namespace jpb::ui {
namespace {
std::atomic<ll::io::Logger*> gLogger{nullptr};
std::mutex                   gTraceMutex;
FILE*                        gTrace = nullptr;
}

void setTraceFile(std::string const& utf8Path) {
    std::lock_guard lock(gTraceMutex);
    if (gTrace) std::fclose(gTrace), gTrace = nullptr;
    std::wstring wide;
    for (size_t i = 0; i < utf8Path.size();) { // UTF-8 to UTF-16 (paths are BMP in practice)
        unsigned char c = utf8Path[i];
        unsigned      cp = c, n = 0;
        if (c >= 0xF0) cp = c & 7, n = 3;
        else if (c >= 0xE0) cp = c & 15, n = 2;
        else if (c >= 0xC0) cp = c & 31, n = 1;
        for (unsigned k = 1; k <= n && i + k < utf8Path.size(); ++k) cp = (cp << 6) | (utf8Path[i + k] & 63);
        i += n + 1;
        wide += cp > 0xFFFF ? L'?' : wchar_t(cp);
    }
    gTrace = _wfsopen(wide.c_str(), L"w", 0x20 /* _SH_DENYWR */);
}

void setLogger(ll::io::Logger* logger) { gLogger = logger; }

void log::write(int level, std::string const& message) {
    {
        std::lock_guard lock(gTraceMutex);
        if (gTrace) {
            SYSTEMTIME t{};
            GetLocalTime(&t);
            std::fputs(std::format("{:02}:{:02}:{:02}.{:03} {}\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, message).c_str(), gTrace);
            std::fflush(gTrace);
        }
    }
    auto* l = gLogger.load();
    if (!l) return;
    if (level == 0) l->info("{}", message);
    else if (level == 1) l->warn("{}", message);
    else l->error("{}", message);
}

} // namespace jpb::ui
