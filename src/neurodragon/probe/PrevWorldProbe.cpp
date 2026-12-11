#include "neurodragon/probe/PrevWorldProbe.h"

#include "neurodragon/utils/Utils.h"
#ifdef TEST
#include "neurodragon/fg/FrameRecorder.h"
#endif

#include <Windows.h>

#include "ll/api/memory/Hook.h"
#include "mc/client/renderer/actor/v2/DataDrivenRendererV2.h"
#include "mc/client/renderer/actor/v2/GameplayRelatedRenderData.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>

namespace neurodragon::probe::prevworld {
namespace {

// 26.51 (disk exe sha256 ada045fd...): the two BgfxFrameExtractor::_insert overloads that
// set PrevBones / PrevWorld. Both start with the same 12 pushes; the frame size differs.
// EXP-0248 confirmed both hooks take, and that they run on the game thread between two
// generateFrame calls.
constexpr std::uintptr_t kActorInsertRva = 0x5EC95F0; // 9 arguments, description: +0 world, +64 PrevWorld
constexpr std::uintptr_t kBatchInsertRva = 0x5EF3720; // 3 arguments
constexpr unsigned char  kActorPrologue[] = {0x55, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56,
                                             0x57, 0x53, 0x48, 0x81, 0xEC, 0x78, 0x0B, 0x00, 0x00};
constexpr unsigned char  kBatchPrologue[] = {0x55, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56,
                                             0x57, 0x53, 0x48, 0x81, 0xEC, 0x28, 0x09, 0x00, 0x00};

std::mutex         gMutex;
std::uintptr_t     gActorTarget{}, gBatchTarget{};
bool               gActorHooked{}, gBatchHooked{}, gGenerateHooked{};
std::atomic<bool>  gFix{true}, gFlipFix{true}, gVerified{false};
std::atomic<unsigned> gApplied{0}, gRejected{0}, gFlips{0}, gInserts{0}, gMoved{0}, gPosMatch{0}, gStepMatch{0},
    gPivots{0}, gPivotUnmapped{0};

// EXP-0249. Camera position generateFrame builds this frame's camera-relative transforms
// with (GameplayRelatedRenderData +8, from the 1.26.32 listing; confirmed at run time
// against the TAA origin, which is its negation). Written on the game thread, read by the
// draw for the check, hence gMutex.
constexpr std::size_t kCameraOffset = 8;
constexpr unsigned    kCams         = 8;
float                 gCams[kCams][3]{};
unsigned              gCamCount{};
ULONGLONG             gLastLog{};
unsigned              gPrevInserts{}, gPrevFlips{}, gPrevApplied{}, gPrevRejected{}; // for the 10 s line
unsigned              gPrevPivots{}, gPrevPivotUnmapped{};

#ifdef TEST
std::size_t readableBytes(void const* p, std::size_t wanted);
bool near3(float const* a, float const* b, float sign, float tolerance);

// EXP-0248 diagnostics: one copy of one build-time argument per source and frame, and the
// order in which the build-time calls came. Not compiled into the release path.
constexpr std::size_t kCopy = 0x400;
constexpr unsigned    kRing = 4; // frames of history per source: the draw can lag the build

struct Capture {
    unsigned      frame{};
    std::size_t   size{};
    unsigned char bytes[kCopy]{};
};

enum Source : unsigned {
    GenerateFrame,
    CamerasSelf,
    CamerasViews,
    Declarator,
    ActorArg2,
    ActorArg4,
    ActorArg5,
    BatchArg2,
    kSources
};
constexpr char const* kSourceNames[kSources] = {"G.renderData", "C.self",  "C.views", "D.camera",
                                                "A.arg2",       "A.arg4",  "A.arg5",  "B.arg2"};

Capture               gCaptures[kSources][kRing];
std::string           gOrder;  // first occurrence of each event this frame, with thread id
unsigned              gFrame{1}; // advanced by the draw
unsigned              gSeen{};   // bit per event tag already in gOrder
std::atomic<unsigned> gActorCalls{0}, gBatchCalls{0};
ULONGLONG             gLastProbeLog{}, gLastFlipLog{};
float                 gSample[16]{};    // one PrevWorld as the game handed it over
float                 gCurSample[16]{}; // what sits at description +0
bool                  gHaveSample{}, gHaveCurSample{};
// QPC ticks between the generateFrame and the first insert: tells whether an insert
// consumes the generateFrame before it.
long long gGenerateTick{}, gGeneratePeriod{}, gActorAfterGenerate{};

long long ticks() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

// Call with gMutex held.
void event(char tag, unsigned bit) {
    if (gSeen & (1u << bit)) return;
    gSeen |= 1u << bit;
    char text[16];
    std::snprintf(text, sizeof(text), "%c@%lu ", tag, GetCurrentThreadId());
    gOrder += text;
}

// Call with gMutex held.
void capture(Source source, void const* p) {
    std::size_t const n = readableBytes(p, kCopy);
    auto&             c = gCaptures[source][gFrame % kRing];
    c.frame             = gFrame;
    c.size              = n;
    if (n) std::memcpy(c.bytes, p, n);
}

// Offsets of an aligned 12- or 16-byte pattern in a capture, as " +0x.." text.
std::string find(Capture const& c, void const* pattern, std::size_t length) {
    std::string out;
    unsigned    hits = 0;
    for (std::size_t off = 0; off + length <= c.size && hits < 3; off += 4) {
        if (std::memcmp(c.bytes + off, pattern, length) == 0) {
            char text[16];
            std::snprintf(text, sizeof(text), "+0x%zx", off);
            out += text;
            ++hits;
        }
    }
    return out;
}

// Offsets where three floats equal -pattern within a millimetre: the TAA origin is the
// negated camera position, and the game-thread copy need not be bit-identical.
std::string findNegated(Capture const& c, float const* pattern) {
    std::string out;
    unsigned    hits = 0;
    if (pattern[0] == 0.0f && pattern[1] == 0.0f && pattern[2] == 0.0f) return out;
    for (std::size_t off = 0; off + 12 <= c.size && hits < 3; off += 4) {
        float v[3];
        std::memcpy(v, c.bytes + off, sizeof(v));
        if (near3(v, pattern, -1.0f, 1e-3f)) {
            char text[16];
            std::snprintf(text, sizeof(text), "+0x%zx", off);
            out += text;
            ++hits;
        }
    }
    return out;
}
#endif

// Call with gMutex held.
float const* cam(unsigned back) { return gCams[(gCamCount + kCams - 1 - back) % kCams]; }

bool near3(float const* a, float const* b, float sign, float tolerance) {
    for (int i = 0; i < 3; ++i)
        if (!(std::fabs(a[i] - sign * b[i]) <= tolerance)) return false;
    return true;
}

// A camera-relative affine matrix with its translation in elements 12..14.
bool affine(float const* m) {
    for (int i = 0; i < 16; ++i)
        if (!std::isfinite(m[i])) return false;
    return m[3] == 0.0f && m[7] == 0.0f && m[11] == 0.0f && std::fabs(m[15] - 1.0f) < 1e-4f
        && std::fabs(m[12]) < 4096.0f && std::fabs(m[13]) < 4096.0f && std::fabs(m[14]) < 4096.0f;
}

// Rows 0..2 are the model's axes. True when X and Z point the other way (more than 150
// degrees apart) while Y keeps its direction: half a turn about the model's own Y.
bool halfTurn(float const* a, float const* b) {
    auto const cosine = [&](int row) {
        float const* p = a + row * 4;
        float const* q = b + row * 4;
        float const  d = p[0] * q[0] + p[1] * q[1] + p[2] * q[2];
        float const  n = std::sqrt((p[0] * p[0] + p[1] * p[1] + p[2] * p[2]) * (q[0] * q[0] + q[1] * q[1] + q[2] * q[2]));
        return n > 0.0f ? d / n : 1.0f;
    };
    return cosine(0) < -0.866f && cosine(2) < -0.866f && cosine(1) > 0.866f;
}

std::size_t readableBytes(void const* p, std::size_t wanted) {
    if (!p) return 0;
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(p, &info, sizeof(info)) == 0) return 0;
    if (info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) return 0;
    auto const begin = reinterpret_cast<std::uintptr_t>(p);
    auto const end   = reinterpret_cast<std::uintptr_t>(info.BaseAddress) + info.RegionSize;
    return begin + wanted <= end ? wanted : static_cast<std::size_t>(end - begin);
}

#ifdef TEST
// EXP-0259 A/B switch for the mesh-offset compensation below. Default on, so a TEST build
// behaves like the release path; switching it off reproduces the ghost in the field without
// a rebuild. Release builds have no switch and always run it.
std::atomic<bool> gPivot{true};
// EXP-0258: the renderer copies 16 floats per palette element, padding to 8.
// Keep partial/unreadable spans distinct from an empty span; no pointers in the log.
std::string paletteSample(void const* desc, std::size_t offset) {
    struct Span { std::int64_t count; unsigned char const* data; } span{};
    if (readableBytes(desc, offset + sizeof(span)) != offset + sizeof(span)) return "no-desc";
    std::memcpy(&span, static_cast<unsigned char const*>(desc) + offset, sizeof(span));
    if (span.count < 1 || span.count > 8) return fmt::format("count:{}", span.count);
    auto size = static_cast<std::size_t>(span.count) * 64;
    unsigned char buf[8 * 64]; SIZE_T got{};
    if (!ReadProcessMemory(GetCurrentProcess(), span.data, buf, size, &got) || got != size)
        return fmt::format("unreadable:{}", span.count);
    static constexpr char hex[] = "0123456789abcdef";
    std::string out(size * 2, '0');
    for (std::size_t j = 0; j < size; ++j) { out[2*j] = hex[buf[j] >> 4]; out[2*j+1] = hex[buf[j] & 15]; }
    return fmt::format("{}:{}", span.count, out);
}
#endif

// Geometry of the actor description the frame extractor receives (EXP-0257/0258): +0 this
// frame's world matrix, +64 the previous one, +192 the current bone span, +208 the previous
// bone span. A span is the renderer's {count, pointer} pair of 16-float matrices, padded to
// 8 per element, so 224 bytes cover all of it.
constexpr std::size_t kDescriptionSize      = 224;
constexpr std::size_t kDescriptionBones     = 192;
constexpr std::size_t kDescriptionPrevBones = 208;

// True when `description + at` holds a bone span that is one rigid body sliding inside the
// model: every bone a pure translation, all of them sharing one horizontal offset while
// their heights may differ (the minecart's parts sit at two heights around one X/Z). `xz`
// gets that offset in model units. Y is deliberately excluded: the half-turn flip is about
// the model's Y and leaves Y alone.
bool rigidTranslation(void const* description, std::size_t at, float* xz) {
    struct Span {
        std::int64_t count;
        void const*  data;
    } span{};
    if (readableBytes(description, kDescriptionSize) != kDescriptionSize) return false;
    auto const p = static_cast<unsigned char const*>(description) + at;
    if (readableBytes(p, sizeof(span)) != sizeof(span)) return false;
    std::memcpy(&span, p, sizeof(span));
    if (span.count < 1 || span.count > 8) return false;
    float      bone[8][16];
    auto const bytes = static_cast<std::size_t>(span.count) * sizeof(bone[0]);
    SIZE_T     got{};
    if (!ReadProcessMemory(GetCurrentProcess(), span.data, bone, bytes, &got) || got != bytes) return false;
    for (std::int64_t i = 0; i < span.count; ++i) {
        for (int j = 0; j < 16; ++j) {
            if (!std::isfinite(bone[i][j])) return false;
            if (j < 12 && std::fabs(bone[i][j] - (j % 5 == 0 ? 1.0f : 0.0f)) > 1e-4f) return false;
        }
        if (std::fabs(bone[i][15] - 1.0f) > 1e-4f) return false;
        if (std::fabs(bone[i][12] - bone[0][12]) > 1e-3f) return false;
        if (std::fabs(bone[i][14] - bone[0][14]) > 1e-3f) return false;
    }
    if (std::fabs(bone[0][12]) > 16.0f || std::fabs(bone[0][14]) > 16.0f) return false;
    xz[0] = bone[0][12];
    xz[1] = bone[0][14];
    return true;
}

// EXP-0250's half-turn fix turns the previous transform to describe the same pose of a
// symmetric model. For a model whose rigid body sits away from its origin, turning the
// model also mirrors that offset about the origin, so the skinned mesh lands on the other
// side of the entity: the frame's motion vectors leave from the wrong place, which at 4x
// fades into a second cart (EXP-0258 reproduced the endpoints from bone + world, EXP-0259
// A/B'd the correction at 4x). The flip negates the model's X and Z rows, so the mesh lost
// twice the offset projected on those rows; adding it back to the translation keeps the
// mesh where it was. `raw` is the transform as the game handed it over and `sent` the one
// the extractor receives; both spans must describe such a body, so a description of a
// different shape is left alone. This reads the description's own bone data -- no model
// height, scale or bone count is assumed (scripts/analysis/fg_cart_guard.py replays
// EXP-0259's log and shows this guard selects exactly the draws the narrow one did).
bool compensateOffset(void const* description, float const* raw, float* sent) {
    float current[2], previous[2];
    if (!rigidTranslation(description, kDescriptionBones, current)) return false;
    if (!rigidTranslation(description, kDescriptionPrevBones, previous)) return false;
    for (int j = 0; j < 3; ++j) sent[12 + j] += 2.0f * (previous[0] * raw[j] + previous[1] * raw[8 + j]);
    return true;
}

// Released in EXP-0260: the compensation is part of the release path. Only TEST builds can
// switch it off, and they default to the shipped behaviour.
bool pivotOn() {
#ifdef TEST
    return gPivot.load(std::memory_order_relaxed);
#else
    return true;
#endif
}

// The stored previous transform is relative to the previous camera; ActorPrepass then
// subtracts u_prevWorldPosOffset from it as if it were relative to the current one.
// `step` is camera now - camera then: subtracting it moves the transform to the current
// camera, so the shader's subtraction lands where it should. False = leave it alone.
bool cameraStep(float* step) {
    if (!gFix.load(std::memory_order_relaxed) || !gVerified.load(std::memory_order_relaxed)) return false;
    std::lock_guard lock(gMutex);
    if (gCamCount < 2) return false;
    float const* now  = cam(0);
    float const* then = cam(1);
    for (int i = 0; i < 3; ++i) {
        step[i] = now[i] - then[i];
        if (!(std::fabs(step[i]) < 8.0f)) return false; // teleport, dimension change
    }
    return true;
}

LL_STATIC_HOOK(
    ActorInsertHook,
    ll::memory::HookPriority::Normal,
    gActorTarget,
    double,
    void*          a1,
    void*          a2,
    void*          a3,
    void*          a4,
    void*          a5,
    std::uintptr_t a6,
    std::uintptr_t a7,
    std::uintptr_t a8,
    void*          a9
) {
#ifdef TEST
    if (gActorCalls.fetch_add(1, std::memory_order_relaxed) == 0) {
        std::lock_guard lock(gMutex);
        event('A', 0);
        capture(ActorArg2, a2);
        capture(ActorArg4, a4);
        capture(ActorArg5, a5);
        gActorAfterGenerate = ticks() - gGenerateTick;
        if (readableBytes(a3, 8) == 8) {
            auto const* m = reinterpret_cast<float const*>(*static_cast<std::uintptr_t*>(a3) + 64);
            if (readableBytes(m - 16, 128) == 128) {
                std::memcpy(gSample, m, sizeof(gSample));
                std::memcpy(gCurSample, m - 16, sizeof(gCurSample));
                gHaveSample = gHaveCurSample = true;
            }
        }
    }
#endif
    if (readableBytes(a3, 8) == 8) {
        // Description: +0 this frame's camera-relative world matrix (EXP-0250: 3876 of 3876
        // inserts had an affine matrix there), +64 the previous frame's.
        auto* w = reinterpret_cast<float*>(*static_cast<std::uintptr_t*>(a3));
        auto* m = w + 16;
        if (readableBytes(w, 128) == 128 && affine(m)) {
            gInserts.fetch_add(1, std::memory_order_relaxed);
            float step[3];
            bool const move = cameraStep(step);
            // EXP-0250: the minecart's yaw comes from the rail and may turn half a circle
            // between two frames; the model looks the same either way, its previous
            // transform does not. Turn the previous one half a circle about the model's
            // own Y axis so both describe the same pose of a symmetric model.
            bool const curOk = affine(w);
            bool const flip  = curOk && halfTurn(w, m);
            if (flip) gFlips.fetch_add(1, std::memory_order_relaxed);
            bool const turn = flip && gFlipFix.load(std::memory_order_relaxed);
            if (move || turn) {
                float saved[16];
                std::memcpy(saved, m, sizeof(saved));
                if (move) {
                    for (int i = 0; i < 3; ++i) m[12 + i] -= step[i];
                    gApplied.fetch_add(1, std::memory_order_relaxed);
                }
                if (turn) {
                    for (int i = 0; i < 3; ++i) {
                        m[i]     = -m[i];
                        m[8 + i] = -m[8 + i];
                    }
                }
                // The flip above is about the model origin; a rigid body that sits away from
                // it would move to the other side, so mirror that offset back as well.
                bool const compensated = move && turn && pivotOn() && compensateOffset(w, saved, m);
                if (move && turn && pivotOn()) {
                    if (compensated) gPivots.fetch_add(1, std::memory_order_relaxed);
                    else gPivotUnmapped.fetch_add(1, std::memory_order_relaxed);
                }
#ifdef TEST
                if (compensated && fg::recorder::wanted()) utils::logger().info("[fg] prevworld offset: applied");
                // Sample the values before origin consumes them, never retain game pointers.
                // Align offline by camera history, not by assuming insert == Present.
                if (fg::recorder::wanted() && curOk && std::fabs(w[12]) < 8 && std::fabs(w[13]) < 8 && std::fabs(w[14]) < 8) {
                    unsigned generation;
                    float eye[3]{};
                    { std::lock_guard lock(gMutex); generation = gCamCount;
                      if (generation) std::memcpy(eye, cam(0), sizeof(eye)); }
                    auto pack = [](float const* a) {
                        return fmt::format("{},{},{},{},{},{},{},{},{},{},{},{}", a[0],a[1],a[2],a[4],a[5],a[6],a[8],a[9],a[10],a[12],a[13],a[14]);
                    };
                    utils::logger().info("[fg] turnPose: tick={} generation={} eye={},{},{} move={} turn={} step={},{},{} cur={} rawPrev={} sentPrev={}",
                        GetTickCount64(), generation, eye[0], eye[1], eye[2], move, turn,
                        move ? step[0] : 0.f, move ? step[1] : 0.f, move ? step[2] : 0.f, pack(w), pack(saved), pack(m));
                    utils::logger().info("[fg] turnPalette: generation={} curWorld={} curBones={} prevBones={}",
                        generation, pack(w), paletteSample(w, kDescriptionBones), paletteSample(w, kDescriptionPrevBones));
                }
#endif
                double const result = origin(a1, a2, a3, a4, a5, a6, a7, a8, a9);
                std::memcpy(m, saved, sizeof(saved)); // the description is the game's: hand it back as it was
                return result;
            }
        } else {
            gRejected.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return origin(a1, a2, a3, a4, a5, a6, a7, a8, a9);
}

LL_STATIC_HOOK(
    BatchInsertHook,
    ll::memory::HookPriority::Normal,
    gBatchTarget,
    double,
    void*          a1,
    void*          a2,
    std::uintptr_t a3
) {
#ifdef TEST
    if (gBatchCalls.fetch_add(1, std::memory_order_relaxed) == 0) {
        std::lock_guard lock(gMutex);
        event('B', 1);
        capture(BatchArg2, a2);
    }
#endif
    // Batch description: +264 count, +272 array of 64-byte previous world matrices.
    float step[3];
    if (cameraStep(step) && readableBytes(reinterpret_cast<void const*>(a3 + 264), 16) == 16) {
        constexpr std::uint64_t kMax  = 512;
        auto const              count = *reinterpret_cast<std::uint64_t const*>(a3 + 264);
        auto*                   first = *reinterpret_cast<float* const*>(a3 + 272);
        if (count != 0 && count <= kMax && readableBytes(first, count * 64) == count * 64) {
            float        saved[kMax][3];
            std::uint8_t done[kMax];
            for (std::uint64_t i = 0; i < count; ++i) {
                float* m = first + i * 16;
                std::memcpy(saved[i], m + 12, sizeof(saved[i]));
                done[i] = affine(m) ? 1 : 0;
                if (done[i]) {
                    for (int k = 0; k < 3; ++k) m[12 + k] -= step[k];
                    gApplied.fetch_add(1, std::memory_order_relaxed);
                } else {
                    gRejected.fetch_add(1, std::memory_order_relaxed);
                }
            }
            double const result = origin(a1, a2, a3);
            for (std::uint64_t i = 0; i < count; ++i)
                if (done[i]) std::memcpy(first + i * 16 + 12, saved[i], sizeof(saved[i]));
            return result;
        }
    }
    return origin(a1, a2, a3);
}

LL_TYPE_INSTANCE_HOOK(
    GenerateFrameHook,
    ll::memory::HookPriority::Normal,
    DataDrivenRendererV2,
    &DataDrivenRendererV2::generateFrame,
    uint,
    ::GameplayRelatedRenderData const& renderData
) {
    {
        std::lock_guard lock(gMutex);
        auto const*     p = reinterpret_cast<unsigned char const*>(&renderData) + kCameraOffset;
        if (readableBytes(p, 12) == 12) {
            std::memcpy(gCams[gCamCount % kCams], p, 12);
            ++gCamCount;
        }
#ifdef TEST
        event('G', 2);
        capture(GenerateFrame, &renderData);
        long long const now = ticks();
        gGeneratePeriod     = now - gGenerateTick;
        gGenerateTick       = now;
#endif
    }
    return origin(renderData);
}

bool prologue(std::uintptr_t target, unsigned char const* bytes, std::size_t size) {
    return readableBytes(reinterpret_cast<void const*>(target), size) == size
        && std::memcmp(reinterpret_cast<void const*>(target), bytes, size) == 0;
}

} // namespace

void install(std::uintptr_t base) {
    if (!gActorHooked && prologue(base + kActorInsertRva, kActorPrologue, sizeof(kActorPrologue))) {
        gActorTarget = base + kActorInsertRva;
        gActorHooked = ActorInsertHook::hook() == 0;
    }
    if (!gBatchHooked && prologue(base + kBatchInsertRva, kBatchPrologue, sizeof(kBatchPrologue))) {
        gBatchTarget = base + kBatchInsertRva;
        gBatchHooked = BatchInsertHook::hook() == 0;
    }
    if (!gGenerateHooked) gGenerateHooked = GenerateFrameHook::hook() == 0;
    utils::diagLogger().info("[fg] prevworld: hooks actor={} batch={} generateFrame={}", gActorHooked ? 1 : 0,
                         gBatchHooked ? 1 : 0, gGenerateHooked ? 1 : 0);
}

void uninstall() {
    if (gActorHooked) ActorInsertHook::unhook();
    if (gBatchHooked) BatchInsertHook::unhook();
    if (gGenerateHooked) GenerateFrameHook::unhook();
    gActorHooked = gBatchHooked = gGenerateHooked = false;
}

bool fixEnabled() { return gFix.load(std::memory_order_relaxed); }
void setFixEnabled(bool on) { gFix.store(on, std::memory_order_relaxed); }
#ifdef TEST
bool pivotEnabled() { return gPivot.load(std::memory_order_relaxed); }
void setPivotEnabled(bool on) { gPivot.store(on,std::memory_order_relaxed); utils::logger().info("[fg] prevworld offset: enabled={}",on); }
#endif
bool flipFixEnabled() { return gFlipFix.load(std::memory_order_relaxed); }
void setFlipFixEnabled(bool on) { gFlipFix.store(on, std::memory_order_relaxed); }
bool fixVerified() { return gVerified.load(std::memory_order_relaxed); }

void noteBuild(void const* self, void const* views) {
#ifdef TEST
    std::lock_guard lock(gMutex);
    event('C', 3);
    capture(CamerasSelf, self);
    capture(CamerasViews, views);
#endif
}

void noteDeclare(void const* camera) {
#ifdef TEST
    std::lock_guard lock(gMutex);
    event('D', 4);
    capture(Declarator, camera);
#endif
}

void noteDraw(float const* camera, float const* current) {
    std::lock_guard lock(gMutex);
#ifdef TEST
    event('T', 5);
#endif
    // EXP-0249: only a frame whose camera moved can tell the two origins apart.
    bool const moved = std::memcmp(camera, camera + 3, 3 * sizeof(float)) != 0;
    if (moved) {
        // Is this draw's TAA origin the negated camera of a recent generateFrame, and is the
        // call before that one this draw's previous origin?
        gMoved.fetch_add(1, std::memory_order_relaxed);
        unsigned const have = gCamCount < kCams ? gCamCount : kCams;
        for (unsigned back = 0; back < have; ++back) {
            if (!near3(cam(back), camera, -1.0f, 2e-3f)) continue;
            gPosMatch.fetch_add(1, std::memory_order_relaxed);
            if (back + 1 < have && near3(cam(back + 1), camera + 3, -1.0f, 2e-3f))
                gStepMatch.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        // Verified once the pairing has held for a while and nearly always holds.
        unsigned const movedCount = gMoved.load(std::memory_order_relaxed);
        unsigned const stepMatch  = gStepMatch.load(std::memory_order_relaxed);
        bool const     verified   = stepMatch >= 30 && stepMatch * 10 >= movedCount * 9;
        if (verified != gVerified.exchange(verified, std::memory_order_relaxed)) {
            utils::diagLogger().info("[fg] prevworld: source verified={} (moved={} stepMatch={})", verified ? 1 : 0,
                                 movedCount, stepMatch);
        }
    }
    ULONGLONG const now = GetTickCount64();
    if (now - gLastLog >= 10000) {
        gLastLog = now;
        unsigned const inserts = gInserts.load(std::memory_order_relaxed);
        unsigned const flips   = gFlips.load(std::memory_order_relaxed);
        unsigned const applied = gApplied.load(std::memory_order_relaxed);
        unsigned const rejected = gRejected.load(std::memory_order_relaxed);
        unsigned const pivots   = gPivots.load(std::memory_order_relaxed);
        unsigned const unmapped = gPivotUnmapped.load(std::memory_order_relaxed);
        utils::diagLogger().info(
            "[fg] prevworld: enabled={} verified={} inserts={} flips={} moved={} stepMatch={} applied={} rejected={} "
            "pivots={} unmapped={}",
            gFix.load() ? 1 : 0, gVerified.load() ? 1 : 0, inserts - gPrevInserts, flips - gPrevFlips,
            gMoved.load(std::memory_order_relaxed), gStepMatch.load(std::memory_order_relaxed), applied - gPrevApplied,
            rejected - gPrevRejected, pivots - gPrevPivots, unmapped - gPrevPivotUnmapped
        );
        gPrevInserts = inserts;
        gPrevFlips   = flips;
        gPrevApplied = applied;
        gPrevRejected = rejected;
        gPrevPivots   = pivots;
        gPrevPivotUnmapped = unmapped;
    }
#ifdef TEST
    if (moved && now - gLastProbeLog >= 2000) {
        gLastProbeLog = now;
        float const delta[3] = {camera[0] - camera[3], camera[1] - camera[4], camera[2] - camera[5]};
        std::string hits;
        for (unsigned s = 0; s < kSources; ++s) {
            for (unsigned age = 0; age < kRing; ++age) {
                if (gFrame < age) break;
                Capture const& c = gCaptures[s][(gFrame - age) % kRing];
                if (c.frame != gFrame - age || !c.size) continue;
                std::string const cur  = find(c, camera, 3 * sizeof(float));
                std::string const prev = find(c, camera + 3, 3 * sizeof(float));
                std::string const dlt  = find(c, delta, 3 * sizeof(float));
                std::string const vp   = find(c, current, 4 * sizeof(float));
                std::string const ncur = s == Declarator ? std::string{} : findNegated(c, camera);
                std::string const nprv = s == Declarator ? std::string{} : findNegated(c, camera + 3);
                if (cur.empty() && prev.empty() && dlt.empty() && vp.empty() && ncur.empty() && nprv.empty()) continue;
                hits += fmt::format(" [{} age={} size={:#x}{}{}{}{}{}{}]", kSourceNames[s], age, c.size,
                                    cur.empty() ? "" : " cur@" + cur, prev.empty() ? "" : " prev@" + prev,
                                    dlt.empty() ? "" : " delta@" + dlt, vp.empty() ? "" : " vp@" + vp,
                                    ncur.empty() ? "" : " -cur@" + ncur, nprv.empty() ? "" : " -prev@" + nprv);
            }
        }
        utils::logger().info("[fg] prevworld probe: order={}actors={} batches={} delta={:.4f},{:.4f},{:.4f} hits:{}", gOrder,
                             gActorCalls.load(std::memory_order_relaxed), gBatchCalls.load(std::memory_order_relaxed),
                             delta[0], delta[1], delta[2], hits.empty() ? " miss" : hits);
        float const none[3]{};
        float const* c = gCamCount ? cam(0) : none;
        std::string  sample{"none"};
        if (gHaveSample) {
            sample.clear();
            for (int i = 0; i < 16; ++i) sample += fmt::format("{}{:.3f}", i ? (i % 4 ? " " : " | ") : "", gSample[i]);
        }
        utils::logger().info(
            "[fg] prevworld fix: enabled={} verified={} moved={} posMatch={} stepMatch={} generatePeriodTicks={} "
            "actorAfterGenerateTicks={} cam={:.4f},{:.4f},{:.4f} sample=[{}]",
            gFix.load() ? 1 : 0, gVerified.load() ? 1 : 0, gMoved.load(), gPosMatch.load(), gStepMatch.load(),
            gGeneratePeriod, gActorAfterGenerate, c[0], c[1], c[2], sample
        );
    }
    if (now - gLastFlipLog >= 2000) {
        gLastFlipLog = now;
        std::string sample{"none"};
        if (gHaveCurSample) {
            sample.clear();
            for (int i = 0; i < 16; ++i) sample += fmt::format("{}{:.3f}", i ? (i % 4 ? " " : " | ") : "", gCurSample[i]);
        }
        unsigned const inserts = gInserts.load(std::memory_order_relaxed);
        unsigned const flips   = gFlips.load(std::memory_order_relaxed);
        utils::logger().info("[fg] prevworld flip: enabled={} inserts={} flips={} cur=[{}]", gFlipFix.load() ? 1 : 0,
                             inserts - gPrevInserts, flips - gPrevFlips, sample);
    }
    ++gFrame;
    gSeen = 0;
    gOrder.clear();
    gActorCalls.store(0, std::memory_order_relaxed);
    gBatchCalls.store(0, std::memory_order_relaxed);
#endif
}

} // namespace neurodragon::probe::prevworld
