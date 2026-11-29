#pragma once
// Test stub for the mod logger: prints to stdout, counts warnings/errors.
#include <cstdio>
#include <format>
#include <string>

namespace neurodragon::utils {
struct StubLogger {
    int warnings = 0, errors = 0;
    template <class... A> void info(std::format_string<A...> f, A&&... a) { std::printf("INFO  %s\n", std::format(f, std::forward<A>(a)...).c_str()); }
    template <class... A> void debug(std::format_string<A...> f, A&&... a) { std::printf("DEBUG %s\n", std::format(f, std::forward<A>(a)...).c_str()); }
    template <class... A> void warn(std::format_string<A...> f, A&&... a) { ++warnings; std::printf("WARN  %s\n", std::format(f, std::forward<A>(a)...).c_str()); }
    template <class... A> void error(std::format_string<A...> f, A&&... a) { ++errors; std::printf("ERROR %s\n", std::format(f, std::forward<A>(a)...).c_str()); }
};
inline StubLogger& logger() { static StubLogger l; return l; }
}
