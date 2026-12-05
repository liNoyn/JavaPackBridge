// Shared bits of the in-game window (ImGui overlay).
// Fonts / OreTheme / Overlay come from Tessera (LGPL-3.0), which took them from ModMenuBE (MIT); see README.
#pragma once

#include <format>
#include <string>
#include <vector>

namespace ll::io {
class Logger;
}

namespace jpb::ui {

void setLogger(ll::io::Logger* logger);
// Also write every window message to this file, flushed line by line (the game's log is
// buffered and loses its last minutes when the game crashes).
void setTraceFile(std::string const& utf8Path);

namespace log {
void write(int level, std::string const& message); // 0 info, 1 warn, 2 error

template <class... Args>
void info(std::format_string<Args...> fmt, Args&&... args) {
    write(0, std::format(fmt, std::forward<Args>(args)...));
}
template <class... Args>
void warn(std::format_string<Args...> fmt, Args&&... args) {
    write(1, std::format(fmt, std::forward<Args>(args)...));
}
template <class... Args>
void error(std::format_string<Args...> fmt, Args&&... args) {
    write(2, std::format(fmt, std::forward<Args>(args)...));
}
} // namespace log

// Every fixed string the window shows (its glyphs are put in the font atlas up front).
std::vector<std::string> allStrings();

} // namespace jpb::ui
