#include "neurodragon/fg/FrameClock.h"

#include "neurodragon/utils/Utils.h"

#include <Windows.h>

#include <atomic>
#include <mutex>

namespace neurodragon::fg::clock {
namespace {

constexpr double      kWindowSeconds = 0.5;
constexpr double      kMaxIntervalS  = 0.25;
constexpr std::size_t kHistory       = 240;

double nowSeconds() {
    static LARGE_INTEGER const frequency = [] {
        LARGE_INTEGER f{};
        ::QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER counter{};
    ::QueryPerformanceCounter(&counter);
    return static_cast<double>(counter.QuadPart) / static_cast<double>(frequency.QuadPart);
}

// Flip-thread state; only onFlip touches it.
double   gLast{};
double   gWindowSeconds{};
unsigned gWindowFlips{};
unsigned gWindowOutput{};
bool     gWindowGenerating{};

// Published.
std::atomic<double>        gRenderedFps{};
std::atomic<double>        gRenderedMs{};
std::atomic<double>        gOutputFps{};
std::atomic<bool>          gGenerating{};
std::atomic<std::uint64_t> gFlips{};
std::mutex                 gHistoryMutex;
std::vector<float>         gHistory;

} // namespace

void onFlip(unsigned presented) {
    double const now = nowSeconds();
    gFlips.fetch_add(1, std::memory_order_relaxed);
    double const last = gLast;
    gLast             = now;
    if (last <= 0.0) return;
    double const delta = now - last;
    if (delta <= 0.0 || delta > kMaxIntervalS) {
        // A stall is not a frame time; restart the window so the rate does not average
        // a loading screen into gameplay.
        gWindowSeconds    = 0.0;
        gWindowFlips      = 0;
        gWindowOutput     = 0;
        gWindowGenerating = false;
        // ... and do not keep showing the pre-stall rate while paused/minimised.
        gRenderedFps.store(0.0, std::memory_order_relaxed);
        gOutputFps.store(0.0, std::memory_order_relaxed);
        gGenerating.store(false, std::memory_order_relaxed);
        return;
    }
    {
        std::lock_guard lock(gHistoryMutex);
        if (gHistory.size() >= kHistory) gHistory.erase(gHistory.begin());
        gHistory.push_back(static_cast<float>(delta * 1000.0));
    }
    gWindowSeconds += delta;
    ++gWindowFlips;
    gWindowOutput += presented >= 1 ? presented : 1u;
    gWindowGenerating = gWindowGenerating || presented >= 2;
    if (gWindowSeconds >= kWindowSeconds) {
        gRenderedFps.store(gWindowFlips / gWindowSeconds, std::memory_order_relaxed);
        gRenderedMs.store(gWindowSeconds * 1000.0 / gWindowFlips, std::memory_order_relaxed);
        gOutputFps.store(gWindowOutput / gWindowSeconds, std::memory_order_relaxed);
        gGenerating.store(gWindowGenerating, std::memory_order_relaxed);
        // Release line every ~10 s (20 windows): what the panel's FPS rows show, so a
        // log can check output = rendered x presented without the panel open.
        static unsigned windows = 0;
        if (++windows % 20 == 0) {
            utils::diagLogger().info(
                "[fg] clock: rendered={:.1f} ms={:.2f} output={:.1f} generating={}",
                gWindowFlips / gWindowSeconds,
                gWindowSeconds * 1000.0 / gWindowFlips,
                gWindowOutput / gWindowSeconds,
                gWindowGenerating ? 1 : 0
            );
        }
        gWindowSeconds    = 0.0;
        gWindowFlips      = 0;
        gWindowOutput     = 0;
        gWindowGenerating = false;
    }
}

Stats stats() {
    Stats out;
    out.renderedFps = gRenderedFps.load(std::memory_order_relaxed);
    out.renderedMs  = gRenderedMs.load(std::memory_order_relaxed);
    out.outputFps   = gOutputFps.load(std::memory_order_relaxed);
    out.generating  = gGenerating.load(std::memory_order_relaxed);
    out.flips       = gFlips.load(std::memory_order_relaxed);
    return out;
}

std::vector<float> history() {
    std::lock_guard lock(gHistoryMutex);
    return gHistory;
}

} // namespace neurodragon::fg::clock
