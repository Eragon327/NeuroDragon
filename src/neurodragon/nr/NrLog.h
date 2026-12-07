#pragma once

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <string>

#include "neurodragon/Log.h"

namespace neurodragon::nr {

// Levels: 0 = info (the user has to know), 1 = warn (degraded but working),
// 2 = error (NR cannot run), 3 = debug (diagnostics, only useful in a ticket).
// Every line leaves through LeviLamina's logger (log::write -> utils::logger());
// inline so NR's translation units share one printf-style call site without
// exporting a symbol for it.
inline void nrLog(int level, char const* format, ...) {
    char    buffer[1024]{};
    va_list args;
    va_start(args, format);
    std::vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);

    neurodragon::log::write(level, buffer);
}

// NGX result codes as user-visible text: the catalogue lives in
// lang/<locale>.json under "nr.result.*", so a release build speaks the user's
// language instead of mixing English enum names with Chinese prose.
std::string getReason(uint32_t exitCode);

} // namespace neurodragon::nr

// Debug line, printf style: TEST build only (src/neurodragon/Test.h). A dropped
// macro evaluates none of its arguments, so a release build does not format
// diagnostics that only a ticket would ever read.
#ifdef TEST
#define NR_DEBUG(...) nrLog(3, __VA_ARGS__)
#else
#define NR_DEBUG(...) ((void)0)
#endif
