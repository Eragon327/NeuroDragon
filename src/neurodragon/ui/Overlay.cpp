#include "neurodragon/ui/Overlay.h"

#include "neurodragon/Config.h"
#include "neurodragon/Log.h"
#include "neurodragon/Test.h"
#include "neurodragon/fg/FrameInputs.h"
#include "neurodragon/fg/FrameRecorder.h"
#include "neurodragon/fg/HudlessProbe.h"
#include "neurodragon/input/KeyBind.h"
#include "neurodragon/nr/D3D12Bridge.h"
#include "neurodragon/probe/RenderProbe.h"
#include "neurodragon/probe/VvInject.h"
#include "neurodragon/probe/VvProbe.h"
#include "neurodragon/vv/VvDlssSr.h"
#include "neurodragon/ui/GameNotice.h"
#include "neurodragon/ui/InputGuard.h"
#include "neurodragon/ui/Menu.h"
#include "neurodragon/ui/Screenshot.h"
#include "neurodragon/ui/Theme.h"
#include "neurodragon/utils/Utils.h"

#include <Windows.h>

// Some SDK revisions of d3d12.h re-define what d3d11on12.h already declares. Rename
// them around the include block (same trick Mangrove/LHolo use) instead of fighting
// the headers.
#define D3D12_FEATURE_DATA_D3D12_OPTIONS D3D12_FEATURE_DATA_D3D12_OPTIONS_LEGACY
#define D3D12_FEATURE_DATA_ARCHITECTURE  D3D12_FEATURE_DATA_ARCHITECTURE_LEGACY
#define D3D12_RAYTRACING_GEOMETRY_DESC   D3D12_RAYTRACING_GEOMETRY_DESC_LEGACY
#include <d3d11.h>
#include <d3d11on12.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#undef D3D12_FEATURE_DATA_D3D12_OPTIONS
#undef D3D12_FEATURE_DATA_ARCHITECTURE
#undef D3D12_RAYTRACING_GEOMETRY_DESC

// Engine headers last, with the shim that lets them coexist with the <d3d12.h> above
// (Macro.h explains the redefinition it suppresses). "key"_tr is the project's one i18n
// idiom (docs/README.md 代码约定).
#include "neurodragon/Macro.h"

#include "ll/api/i18n/I18n.h"

using ll::i18n_literals::operator""_tr;

#include <MinHook.h>
#include <backends/imgui_impl_dx11.h>
#include <backends/imgui_impl_win32.h>
#include <imgui.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

// The backend header no longer declares this in newer ImGui revisions.
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace neurodragon::ui {
namespace {

// ---------------------------------------------------------------------------
// DXGI / D3D entry points
// ---------------------------------------------------------------------------

using PresentFn       = HRESULT(__stdcall*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn      = HRESULT(__stdcall*)(IDXGISwapChain1*, UINT, UINT, DXGI_PRESENT_PARAMETERS const*);
using ResizeBuffersFn = HRESULT(__stdcall*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using ResizeBuffers1Fn =
    HRESULT(__stdcall*)(IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT, UINT const*, IUnknown* const*);
using ExecuteCommandListsFn = void(__stdcall*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);

// Vtable slots are stable ABI positions: the addresses are taken once from
// throw-away objects of each interface.
constexpr size_t kPresentVtableIndex             = 8;
constexpr size_t kResizeBuffersVtableIndex       = 13;
constexpr size_t kPresent1VtableIndex            = 22;
constexpr size_t kResizeBuffers1VtableIndex      = 39;
constexpr size_t kExecuteCommandListsVtableIndex = 10;

// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------

constexpr ULONGLONG kToastLifetimeMs = 2200;

// "Give the mouse back" message: Present runs on the render thread and must not
// touch the cursor state while the game is dispatching input messages.
constexpr UINT kMsgRestoreGameMouse = WM_APP + 0x201;

// Font atlas build and font texture creation both happen inside the first
// ImGui_ImplDX11_NewFrame(). While the panel is closed no frame is recorded, so
// without this warm-up the whole cost lands on the frame the player opens the
// panel for the first time - a visible one-second hitch. Spend it on a loading
// screen instead.
constexpr int kWarmupFrames = 2;

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

PresentFn             gOriginalPresent{};
Present1Fn            gOriginalPresent1{};
ResizeBuffersFn       gOriginalResizeBuffers{};
ResizeBuffers1Fn      gOriginalResizeBuffers1{};
ExecuteCommandListsFn gOriginalExecuteCommandLists{};

void* gPresentTarget{};
void* gPresent1Target{};
void* gResizeBuffersTarget{};
void* gResizeBuffers1Target{};
void* gExecuteCommandListsTarget{};

ID3D11Device*        gDevice{};
ID3D11DeviceContext* gDeviceContext{};
ID3D11On12Device*    gDevice11On12{};
ID3D12CommandQueue*  gGameQueue{};

HWND    gWindow{};
WNDPROC gOriginalWndProc{};

std::atomic_bool gInstalled{false};
std::atomic_bool gShuttingDown{false};
std::atomic_bool gRendering{false};
std::atomic_bool gImGuiReady{false};
std::atomic_bool gVisible{false};
bool             gGraphicsReady{};
bool             gVisibleLastFrame{};
std::mutex       gResourceMutex;

int gWarmupFrames{};

// Input bookkeeping: what the game has been told is down, so opening the panel can
// synthesise the matching releases instead of leaving the player walking forward.
bool                  gConsumeEscapeRelease{};
std::array<bool, 256> gGameKeysDown{};
std::array<bool, 5>   gGameMouseButtonsDown{};

// The four hotkeys. The panel thread writes them (refreshKeys), the window thread
// reads a snapshot per key event; a combination is a vector, so they cannot be
// atomics.
struct KeyBindings {
    input::KeyBind toggle;
    input::KeyBind nrToggle;
    input::KeyBind nrReset;
    input::KeyBind screenshot;
};
std::mutex  gKeysMutex;
KeyBindings gKeys{};

// Which keys the window thread currently sees held. Updated for every key/mouse
// event in both panel states, because the toggle combination has to stay recognisable
// while the panel is open. Window thread only.
std::array<bool, input::kMaxVirtualKey> gHeldKeys{};
// Keys whose key-down was swallowed by a hotkey: their key-up has to be swallowed
// too, or the game sees a release it never saw a press for.
std::array<bool, input::kMaxVirtualKey> gConsumedKeyReleases{};

// Rebinding capture. Modal: while it is active every key and mouse button is
// consumed and collected in press order, and the commit happens once all of them are
// released again. The result is polled by the panel on its next frame, so the window
// thread never touches panel state.
std::atomic_bool                        gCapturingKey{false};
std::mutex                              gCaptureMutex;
std::vector<int>                        gCaptureCandidate;
std::array<bool, input::kMaxVirtualKey> gCaptureDown{};
bool                                    gCaptureAnyReleased{};
std::optional<input::KeyBind>           gCapturedKeys{};

// Screenshot request. The window thread raises it, the render thread consumes it at
// the next Present and copies the frame *before* drawing the panel, so the PNG never
// contains the overlay.
std::atomic_bool gScreenshotRequested{false};
std::wstring     gScreenshotDirectory;

// Toast.
std::mutex  gToastMutex;
std::string gToastText;
ULONGLONG   gToastExpireAt{};

// Frame timing (published to the panel).
std::mutex                 gFrameHistoryMutex;
std::vector<float>         gFrameHistory;
double                     gLastPresentSeconds{};
double                     gAccumulatedSeconds{};
unsigned                   gAccumulatedFrames{};
std::atomic<double>        gFps{0.0};
std::atomic<double>        gFrameMs{0.0};
std::atomic<std::uint64_t> gFrameCount{0};

auto& logger() { return neurodragon::utils::logger(); }

// ---------------------------------------------------------------------------
// Threading model (read before editing this file)
//
// The window procedure runs on the game's main thread; rendering runs on the
// thread that calls Present. ImGui is single threaded, with exactly two touch
// points: the window thread feeds input (WndProcHandler + the window's state), the
// render thread runs NewFrame/Render and publishes read-only snapshots if the
// window thread needs them. Do not call ImGui from the window thread unless it is
// an input function.
//
// Never write diagnostics with std::printf from inside the game process: a console
// in QuickEdit mode blocks the writer, which looks exactly like a hang. Every line
// here goes through the mod logger.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Window / input
// ---------------------------------------------------------------------------

HWND findGameWindow() {
    struct Search {
        DWORD pid;
        HWND  result;
    } search{GetCurrentProcessId(), nullptr};

    EnumWindows(
        [](HWND window, LPARAM parameter) -> BOOL {
            auto& state = *reinterpret_cast<Search*>(parameter);
            DWORD pid{};
            GetWindowThreadProcessId(window, &pid);
            if (pid == state.pid && IsWindowVisible(window) && GetWindow(window, GW_OWNER) == nullptr) {
                state.result = window;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&search)
    );
    return search.result;
}

LRESULT forwardToGame(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if ((message == WM_KEYDOWN || message == WM_SYSKEYDOWN) && wParam < gGameKeysDown.size()) {
        gGameKeysDown[static_cast<size_t>(wParam)] = true;
    } else if ((message == WM_KEYUP || message == WM_SYSKEYUP) && wParam < gGameKeysDown.size()) {
        gGameKeysDown[static_cast<size_t>(wParam)] = false;
    }
    switch (message) {
    case WM_LBUTTONDOWN:
        gGameMouseButtonsDown[0] = true;
        break;
    case WM_LBUTTONUP:
        gGameMouseButtonsDown[0] = false;
        break;
    case WM_RBUTTONDOWN:
        gGameMouseButtonsDown[1] = true;
        break;
    case WM_RBUTTONUP:
        gGameMouseButtonsDown[1] = false;
        break;
    case WM_MBUTTONDOWN:
        gGameMouseButtonsDown[2] = true;
        break;
    case WM_MBUTTONUP:
        gGameMouseButtonsDown[2] = false;
        break;
    case WM_XBUTTONDOWN:
        gGameMouseButtonsDown[GET_XBUTTON_WPARAM(wParam) == XBUTTON1 ? 3 : 4] = true;
        break;
    case WM_XBUTTONUP:
        gGameMouseButtonsDown[GET_XBUTTON_WPARAM(wParam) == XBUTTON1 ? 3 : 4] = false;
        break;
    default:
        break;
    }

    if (gOriginalWndProc) return CallWindowProcW(gOriginalWndProc, window, message, wParam, lParam);
    return DefWindowProcW(window, message, wParam, lParam);
}

// The game already received these presses; send the releases now, or the player
// keeps moving / digging while the panel is open.
void releaseGameInput(HWND window) {
    InputHandoffScope handoff; // our own guard hooks must not eat the synthetic events

    for (size_t key = 0; key < gGameKeysDown.size(); ++key) {
        if (!gGameKeysDown[key]) continue;

        auto const virtualKey = static_cast<UINT>(key);
        auto const scanCode   = MapVirtualKeyW(virtualKey, MAPVK_VK_TO_VSC);
        LPARAM     keyUp      = 1 | (static_cast<LPARAM>(scanCode) << 16) | (1LL << 30) | (1LL << 31);
        auto const systemKey  = virtualKey == VK_MENU || virtualKey == VK_LMENU || virtualKey == VK_RMENU;
        forwardToGame(window, systemKey ? WM_SYSKEYUP : WM_KEYUP, virtualKey, keyUp);
    }

    POINT cursor{};
    GetCursorPos(&cursor);
    ScreenToClient(window, &cursor);
    auto const                    position = MAKELPARAM(cursor.x, cursor.y);
    constexpr std::array<UINT, 5> kUpMessages{WM_LBUTTONUP, WM_RBUTTONUP, WM_MBUTTONUP, WM_XBUTTONUP, WM_XBUTTONUP};
    for (size_t button = 0; button < gGameMouseButtonsDown.size(); ++button) {
        if (!gGameMouseButtonsDown[button]) continue;

        WPARAM buttonParam{};
        if (button == 3) buttonParam = MAKEWPARAM(0, XBUTTON1);
        if (button == 4) buttonParam = MAKEWPARAM(0, XBUTTON2);
        forwardToGame(window, kUpMessages[button], buttonParam, position);
    }
}

// Park the cursor in the client centre before the game grabs it again, otherwise
// the camera snaps by however far the cursor drifted across the panel.
bool confineCursorToClientCenter(HWND window) {
    RECT clientRect{};
    if (!window || !GetClientRect(window, &clientRect)) return false;

    POINT topLeft{clientRect.left, clientRect.top};
    POINT bottomRight{clientRect.right, clientRect.bottom};
    if (!ClientToScreen(window, &topLeft) || !ClientToScreen(window, &bottomRight)) return false;

    RECT const screenRect{topLeft.x, topLeft.y, bottomRight.x, bottomRight.y};
    if (!ClipCursor(&screenRect)) return false;
    return SetCursorPos((screenRect.left + screenRect.right) / 2, (screenRect.top + screenRect.bottom) / 2) != FALSE;
}

bool isMenuInputMessage(UINT message) {
    switch (message) {
    case WM_INPUT:
    case WM_INPUT_DEVICE_CHANGE:
    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    case WM_XBUTTONDOWN:
    case WM_XBUTTONUP:
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
    case WM_CHAR:
        return true;
    default:
        return false;
    }
}

LRESULT consumeMenuInputMessage(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    // Foreground raw input must still reach DefWindowProc for User32's cleanup, but
    // it must not reach the game.
    if (message == WM_INPUT) return DefWindowProcW(window, message, wParam, lParam);
    return 1;
}

// ---------------------------------------------------------------------------
// Hotkeys
// ---------------------------------------------------------------------------

struct PressedKey {
    int  code{}; // VK-space key code, 0 when the message is not a key at all
    bool down{};
};

// One window message as a key state. Mouse buttons are decoded into the same VK
// space the bindings use (input::kMouseLeft..kMouseX2), which is why a combination
// such as "X + right mouse button" needs no special case anywhere below.
[[nodiscard]] PressedKey decodePressedKey(UINT message, WPARAM wParam) {
    switch (message) {
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        return {static_cast<int>(wParam), true};
    case WM_KEYUP:
    case WM_SYSKEYUP:
        return {static_cast<int>(wParam), false};

    // With CS_DBLCLKS the second press of a double click arrives as DBLCLK instead
    // of DOWN; both mean "pressed".
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        return {input::kMouseLeft, true};
    case WM_LBUTTONUP:
        return {input::kMouseLeft, false};
    case WM_RBUTTONDOWN:
    case WM_RBUTTONDBLCLK:
        return {input::kMouseRight, true};
    case WM_RBUTTONUP:
        return {input::kMouseRight, false};
    case WM_MBUTTONDOWN:
    case WM_MBUTTONDBLCLK:
        return {input::kMouseMiddle, true};
    case WM_MBUTTONUP:
        return {input::kMouseMiddle, false};
    case WM_XBUTTONDOWN:
    case WM_XBUTTONDBLCLK:
        return {GET_XBUTTON_WPARAM(wParam) == XBUTTON1 ? input::kMouseX1 : input::kMouseX2, true};
    case WM_XBUTTONUP:
        return {GET_XBUTTON_WPARAM(wParam) == XBUTTON1 ? input::kMouseX1 : input::kMouseX2, false};
    default:
        return {};
    }
}

// ---------------------------------------------------------------------------
// Input diagnostics (TEST builds only)
// ---------------------------------------------------------------------------
//
// Everything in these two blocks is a formatter, never a decision: no return value,
// no held-key bit and no hotkey match may depend on it. Every line carries
// GetTickCount64 so a log can be lined up with the game's own timeline, and every
// format string is a literal - key names and typed characters are arguments, so text
// the player types can never become a format string or re-format the log it lands in.
//
//   [input] t=812345 key msg=WM_KEYDOWN vk=0x58(88) name="X" state=down repeat=0 ...
//   [input] t=812345 char msg=WM_CHAR cp=U+000D <control> ...
//   [input] t=812345 dispatch consume msg=WM_KEYDOWN vk=0x58(88) reason=hotkey panel=0
//   [input] t=812345 shortcut action=TogglePanel combo="X + C" held="X + C" panel=0
//   [input] t=812345 capture press vk=0x58(88) name="X" repeat=0 candidate="X"
//   [input] t=812345 panel visible=1
//
// A key produces one `key` line and one `dispatch` line saying where it went, so
// "the game never saw my key" is answerable from the log alone: `consume` plus the
// reason names the early return that took it.
#ifdef TEST

// Only messages that carry a key or a character are traced per dispatch: WM_MOUSEMOVE,
// WM_INPUT and the rest arrive hundreds of times per second and would bury them.
[[nodiscard]] bool isCharMessage(UINT message) {
    if (message == WM_CHAR || message == WM_SYSCHAR || message == WM_IME_CHAR) return true;
#ifdef WM_UNICHAR
    if (message == WM_UNICHAR) return true;
#endif
    return false;
}

[[nodiscard]] std::string messageName(UINT message) {
    switch (message) {
    case WM_KEYDOWN:
        return "WM_KEYDOWN";
    case WM_KEYUP:
        return "WM_KEYUP";
    case WM_SYSKEYDOWN:
        return "WM_SYSKEYDOWN";
    case WM_SYSKEYUP:
        return "WM_SYSKEYUP";
    case WM_CHAR:
        return "WM_CHAR";
    case WM_SYSCHAR:
        return "WM_SYSCHAR";
    case WM_IME_CHAR:
        return "WM_IME_CHAR";
#ifdef WM_UNICHAR
    case WM_UNICHAR:
        return "WM_UNICHAR";
#endif
    case WM_LBUTTONDOWN:
        return "WM_LBUTTONDOWN";
    case WM_LBUTTONUP:
        return "WM_LBUTTONUP";
    case WM_LBUTTONDBLCLK:
        return "WM_LBUTTONDBLCLK";
    case WM_RBUTTONDOWN:
        return "WM_RBUTTONDOWN";
    case WM_RBUTTONUP:
        return "WM_RBUTTONUP";
    case WM_RBUTTONDBLCLK:
        return "WM_RBUTTONDBLCLK";
    case WM_MBUTTONDOWN:
        return "WM_MBUTTONDOWN";
    case WM_MBUTTONUP:
        return "WM_MBUTTONUP";
    case WM_MBUTTONDBLCLK:
        return "WM_MBUTTONDBLCLK";
    case WM_XBUTTONDOWN:
        return "WM_XBUTTONDOWN";
    case WM_XBUTTONUP:
        return "WM_XBUTTONUP";
    case WM_XBUTTONDBLCLK:
        return "WM_XBUTTONDBLCLK";
    default:
        return fmt::format("0x{:04X}", message);
    }
}

// A typed character as UTF-8, with the ones that would break the log line spelled
// out instead: a newline, a tab or an escape byte in latest.log must not be able to
// re-format the file it is written to, and a lone surrogate has no UTF-8 form at all
// (WM_CHAR delivers a surrogate pair as two messages).
[[nodiscard]] std::string charTraceText(UINT message, WPARAM wParam) {
#ifdef WM_UNICHAR
    // 0xFFFF is User32 asking "do you handle WM_UNICHAR at all?", not typed text.
    if (message == WM_UNICHAR && wParam == UNICODE_NOCHAR) return "<UNICODE_NOCHAR probe>";
#endif

    auto const code = static_cast<unsigned int>(wParam);
    if (code >= 0xD800 && code <= 0xDFFF) return fmt::format("U+{:04X} <lone surrogate>", code);
    if (code > 0x10FFFF) return fmt::format("U+{:04X} <out of range>", code);
    if (code < 0x20 || code == 0x7F || (code >= 0x80 && code <= 0x9F) || code == 0x2028 || code == 0x2029) {
        return fmt::format("U+{:04X} <control>", code);
    }

    std::string utf8;
    if (code < 0x80) {
        utf8.push_back(static_cast<char>(code));
    } else if (code < 0x800) {
        utf8.push_back(static_cast<char>(0xC0 | (code >> 6)));
        utf8.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    } else if (code < 0x10000) {
        utf8.push_back(static_cast<char>(0xE0 | (code >> 12)));
        utf8.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
        utf8.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    } else {
        utf8.push_back(static_cast<char>(0xF0 | (code >> 18)));
        utf8.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
        utf8.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
        utf8.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    }

    std::string escaped;
    escaped.reserve(utf8.size());
    for (char unit : utf8) {
        if (unit == '"' || unit == '\\') escaped.push_back('\\');
        escaped.push_back(unit);
    }
    return fmt::format("U+{:04X} \"{}\"", code, escaped);
}

// Everything the window thread currently sees held, as "Ctrl + Shift + C". The
// matching rule is "every key of the combination is held", so a shortcut line without
// this cannot explain why another binding did not fire.
[[nodiscard]] std::string heldKeysText() {
    std::vector<int> held;
    for (size_t key = 0; key < gHeldKeys.size(); ++key) {
        if (gHeldKeys[key]) held.push_back(static_cast<int>(key));
    }
    return input::formatCombo(held);
}

// The event line for one window message, written before any branch can return: a key
// that a hotkey, the rebinding capture or the panel swallows is still in the log, and
// `repeat` is the state before this message was allowed to change it.
void traceInputEvent(UINT message, WPARAM wParam) {
    auto const [code, down] = decodePressedKey(message, wParam);
    bool const capturing    = gCapturingKey.load(std::memory_order_acquire);

    if (code != 0) {
        bool repeat{};
        if (down && input::isValidKey(code)) {
            if (capturing) {
                // The window thread's held array is not updated while a capture owns
                // the keys; the capture's own press list answers "already down" there.
                auto const preview = Overlay::getInstance().capturePreview();
                repeat             = std::ranges::find(preview, code) != preview.end();
            } else {
                repeat = gHeldKeys[static_cast<size_t>(code)];
            }
        }
        logger().debug(
            "[input] t={} key msg={} vk=0x{:02X}({}) name=\"{}\" state={} repeat={} held=\"{}\" panel={} imgui={} capture={}",
            GetTickCount64(),
            messageName(message),
            static_cast<unsigned>(code),
            code,
            input::keyName(code),
            down ? "down" : "up",
            repeat ? 1 : 0,
            heldKeysText(),
            Overlay::getInstance().isVisible() ? 1 : 0,
            gImGuiReady.load(std::memory_order_acquire) ? 1 : 0,
            capturing ? 1 : 0
        );
        return;
    }

    if (isCharMessage(message)) {
        logger().debug(
            "[input] t={} char msg={} cp={} panel={} imgui={} capture={}",
            GetTickCount64(),
            messageName(message),
            charTraceText(message, wParam),
            Overlay::getInstance().isVisible() ? 1 : 0,
            gImGuiReady.load(std::memory_order_acquire) ? 1 : 0,
            capturing ? 1 : 0
        );
    }
}

// Where a message went: "forward" means the game sees it, "consume" means it was
// swallowed. Written at the early returns of windowProc, non key/char messages stay
// silent so the log keeps one line per real input.
void traceDispatch(UINT message, WPARAM wParam, char const* verb, char const* reason) {
    auto const code = decodePressedKey(message, wParam).code;
    if (code == 0 && !isCharMessage(message)) return;

    if (code == 0) {
        logger().debug(
            "[input] t={} dispatch {} msg={} reason={} panel={}",
            GetTickCount64(),
            verb,
            messageName(message),
            reason,
            Overlay::getInstance().isVisible() ? 1 : 0
        );
        return;
    }
    logger().debug(
        "[input] t={} dispatch {} msg={} vk=0x{:02X}({}) reason={} panel={}",
        GetTickCount64(),
        verb,
        messageName(message),
        static_cast<unsigned>(code),
        code,
        reason,
        Overlay::getInstance().isVisible() ? 1 : 0
    );
}

#endif

[[nodiscard]] KeyBindings keyBindingsSnapshot() {
    std::lock_guard lock(gKeysMutex);
    return gKeys;
}

enum class HotkeyAction { None, TogglePanel, NrToggle, NrReset, Screenshot };

// Which action the key that just went down triggers, if any.
//
// The panel toggle and the screenshot key work in both panel states; the NR keys do
// not while the panel is open (a modal panel owns the keyboard). When more than one
// binding matches, the one with the most keys wins - that is what lets `C` and
// `X + C` coexist. On an equal count the order of the table decides, so an exact
// duplicate still has a predictable winner (the panel warns about the duplicate
// instead of leaving it to chance).
[[nodiscard]] HotkeyAction matchHotkey(int virtualKey, KeyBindings const& keys, bool panelOpen) {
    struct Candidate {
        input::KeyBind const* keys;
        HotkeyAction          action;
        bool                  armed;
    };
    std::array<Candidate, 4> const candidates{{
        {&keys.toggle, HotkeyAction::TogglePanel, true},
        {&keys.nrToggle, HotkeyAction::NrToggle, !panelOpen},
        {&keys.nrReset, HotkeyAction::NrReset, !panelOpen},
        {&keys.screenshot, HotkeyAction::Screenshot, true},
    }};

    input::KeyBind const* best   = nullptr;
    HotkeyAction          action = HotkeyAction::None;
    for (auto const& candidate : candidates) {
        if (!candidate.armed || candidate.keys->empty()) continue;
        if (candidate.keys->trigger() != virtualKey) continue;
        if (!candidate.keys->allHeld(gHeldKeys)) continue;
        if (best && candidate.keys->size() <= best->size()) continue;
        best   = candidate.keys;
        action = candidate.action;
    }
    return action;
}

void performHotkeyAction(HWND window, HotkeyAction action) {
    switch (action) {
    case HotkeyAction::TogglePanel: {
        auto& overlay = Overlay::getInstance();
        overlay.toggle();
        // Opening the panel means the game keeps believing every key held at that
        // moment is still held; release them or the player walks forward.
        if (overlay.isVisible()) releaseGameInput(window);
        break;
    }
    case HotkeyAction::NrToggle:
        config::get().nr.enabled = !config::get().nr.enabled;
        log::write(0, config::get().nr.enabled ? "nr.info.hotkeyOn"_tr() : "nr.info.hotkeyOff"_tr());
        break;
    case HotkeyAction::NrReset:
        nr::nrRequestReset();
        log::write(0, "nr.info.hotkeyReset"_tr());
        break;
    case HotkeyAction::Screenshot:
        gScreenshotRequested.store(true, std::memory_order_release);
#ifdef TEST
        if (gHeldKeys[VK_CONTROL]) {
            nr::nrRequestReset();
            ND_DEBUG("[nr] tone dump reset requested (Ctrl+F2)");
        }
        probe::requestNrToneDump();
#endif
        break;
    case HotkeyAction::None:
        break;
    }
}

#ifdef TEST
// The shortcut lines print the action name and the combination that actually fired,
// which is what separates "the hotkey did not match" from "the hotkey matched but the
// action did nothing". Both tables below mirror matchHotkey's candidate list; an
// action has exactly one binding, so the lookup is unambiguous.
[[nodiscard]] char const* hotkeyActionName(HotkeyAction action) {
    switch (action) {
    case HotkeyAction::TogglePanel:
        return "TogglePanel";
    case HotkeyAction::NrToggle:
        return "NrToggle";
    case HotkeyAction::NrReset:
        return "NrReset";
    case HotkeyAction::Screenshot:
        return "Screenshot";
    case HotkeyAction::None:
        break;
    }
    return "None";
}

[[nodiscard]] input::KeyBind const* bindingForAction(KeyBindings const& keys, HotkeyAction action) {
    switch (action) {
    case HotkeyAction::TogglePanel:
        return &keys.toggle;
    case HotkeyAction::NrToggle:
        return &keys.nrToggle;
    case HotkeyAction::NrReset:
        return &keys.nrReset;
    case HotkeyAction::Screenshot:
        return &keys.screenshot;
    case HotkeyAction::None:
        break;
    }
    return nullptr;
}

// 'panelOpen' is the state the match was decided on, i.e. before the action itself
// could change it; the panel line (or the dispatch line) right after it shows the
// state the action left behind.
void traceShortcut(char const* action, std::string const& combo, bool panelOpen) {
    logger().debug(
        "[input] t={} shortcut action={} combo=\"{}\" held=\"{}\" panel={}",
        GetTickCount64(),
        action,
        combo,
        heldKeysText(),
        panelOpen ? 1 : 0
    );
}
#endif

// ---------------------------------------------------------------------------
// Rebinding capture
// ---------------------------------------------------------------------------

void clearCaptureState() {
    gCaptureCandidate.clear();
    gCaptureDown.fill(false);
    gCaptureAnyReleased = false;
}

// Publishes the result and ends the capture. Called from the window thread; the
// panel picks the value up with takeCapturedKeys().
void finishCapture(std::optional<input::KeyBind> result) {
#ifdef TEST
    std::string trace; // formatted under the lock, written after it
#endif
    {
        std::lock_guard lock(gCaptureMutex);
        if (!gCapturingKey.exchange(false, std::memory_order_acq_rel)) return;
        gCapturedKeys = std::move(result);
        clearCaptureState();
#ifdef TEST
        if (!gCapturedKeys) {
            trace = "cancel";
        } else if (gCapturedKeys->empty()) {
            trace = "unbind (empty combination)";
        } else {
            trace = fmt::format("commit combo=\"{}\"", gCapturedKeys->display());
        }
#endif
    }
#ifdef TEST
    logger().debug("[input] t={} capture end: {}", GetTickCount64(), trace);
#endif
}

// @returns whether the message belonged to the capture and must reach neither the
// game nor ImGui.
bool handleCaptureMessage(UINT message, WPARAM wParam) {
    auto const [code, down] = decodePressedKey(message, wParam);
    if (code == 0) return false;
    if (!input::isValidKey(code)) {
#ifdef TEST
        logger().debug(
            "[input] t={} capture swallow msg={} vk=0x{:02X}({}) note=outside-vk-range",
            GetTickCount64(),
            messageName(message),
            static_cast<unsigned>(code),
            code
        );
#endif
        return true; // outside the VK range: swallow, ignore
    }

    auto const index = static_cast<size_t>(code);

    if (!down) {
        gCaptureDown[index] = false;

        std::optional<input::KeyBind> confirmed;
        {
            std::lock_guard lock(gCaptureMutex);
            // The combination is complete once every key of the candidate has been
            // released again. Single keys and combinations are then the same gesture:
            // press G, release G; press X, press C, release X, release C.
            if (std::ranges::find(gCaptureCandidate, code) != gCaptureCandidate.end()) gCaptureAnyReleased = true;
            if (gCaptureAnyReleased && !gCaptureCandidate.empty()) {
                auto const allReleased = std::ranges::none_of(gCaptureCandidate, [](int key) {
                    return gCaptureDown[static_cast<size_t>(key)];
                });
                // A combination made of modifiers only is not committed: holding Ctrl
                // to sprint and letting go would otherwise bind "Ctrl" and fire on
                // every sprint. The capture stays open, so pressing a normal key next
                // completes it.
                auto const hasNormalKey = std::ranges::any_of(gCaptureCandidate, [](int key) {
                    return !input::isModifierKey(key);
                });
                if (allReleased && hasNormalKey) confirmed = input::KeyBind::make(gCaptureCandidate);
            }
        }
#ifdef TEST
        // Logged while the candidate is still intact: finishCapture() clears it.
        logger().debug(
            "[input] t={} capture release msg={} vk=0x{:02X}({}) name=\"{}\" candidate=\"{}\" commit={}",
            GetTickCount64(),
            messageName(message),
            static_cast<unsigned>(code),
            code,
            input::keyName(code),
            input::formatCombo(Overlay::getInstance().capturePreview()),
            confirmed ? 1 : 0
        );
#endif
        if (confirmed) finishCapture(std::move(confirmed));
        return true;
    }

    if (code == VK_ESCAPE) {
        // Esc is "unbind", not "cancel": the commit is an empty combination. The real
        // cancel (panel closed, overlay uninstalled) goes through cancelKeyCapture().
#ifdef TEST
        logger().debug("[input] t={} capture: Esc means unbind, not cancel", GetTickCount64());
#endif
        finishCapture(input::KeyBind{});
        return true;
    }

#ifdef TEST
    bool const wasPressed = gCaptureDown[index];
#endif
    if (!gCaptureDown[index]) {
        std::lock_guard lock(gCaptureMutex);
        if (std::ranges::find(gCaptureCandidate, code) == gCaptureCandidate.end()) {
            gCaptureCandidate.push_back(code);
        }
    }
    gCaptureDown[index] = true;
#ifdef TEST
    logger().debug(
        "[input] t={} capture press msg={} vk=0x{:02X}({}) name=\"{}\" repeat={} candidate=\"{}\"",
        GetTickCount64(),
        messageName(message),
        static_cast<unsigned>(code),
        code,
        input::keyName(code),
        wasPressed ? 1 : 0,
        input::formatCombo(Overlay::getInstance().capturePreview())
    );
#endif
    return true;
}

LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
#ifdef TEST
    // First statement in the dispatcher on purpose: whatever branch below returns
    // early, the key or character that entered is in the log before any of them runs.
    traceInputEvent(message, wParam);
#endif

    if (message == kMsgRestoreGameMouse) {
        ::SetCursor(::LoadCursorW(nullptr, IDC_ARROW));
        confineCursorToClientCenter(window);
        return 0;
    }

    if (message == WM_KILLFOCUS || (message == WM_ACTIVATEAPP && wParam == FALSE)) {
        // Losing focus can eat the key-ups of a combination that is still held;
        // forget everything, or the next press looks like auto-repeat forever.
        gHeldKeys.fill(false);
        gConsumedKeyReleases.fill(false);
        gConsumeEscapeRelease = false;
        ClipCursor(nullptr);
        Overlay::getInstance().cancelKeyCapture();
#ifdef TEST
        logger().debug(
            "[input] t={} focus lost msg={}: held keys and any running capture were dropped",
            GetTickCount64(),
            messageName(message)
        );
#endif
    }

    auto const imguiReady = gImGuiReady.load(std::memory_order_acquire);
    if (!imguiReady) {
#ifdef TEST
        traceDispatch(message, wParam, "forward", "imgui-not-ready");
#endif
        return forwardToGame(window, message, wParam, lParam);
    }

    // 0) Rebinding capture owns every key and mouse button until it commits. Runs
    //    before everything else, so captured keys leak into neither ImGui nor the
    //    game.
    if (gCapturingKey.load(std::memory_order_acquire) && handleCaptureMessage(message, wParam)) {
#ifdef TEST
        traceDispatch(message, wParam, "consume", "rebinding-capture");
#endif
        return 1;
    }

    bool const panelOpen = Overlay::getInstance().isVisible();

    // 1) Hotkeys, in both panel states. A swallowed key-down keeps swallowing its
    //    auto-repeat (the trigger stays marked until its key-up), and the key-up is
    //    swallowed too - otherwise the game would see a release without a press.
    if (auto const pressed = decodePressedKey(message, wParam);
        pressed.code != 0 && input::isValidKey(pressed.code)) {
        auto const index = static_cast<size_t>(pressed.code);
        if (pressed.down) {
            if (gHeldKeys[index]) {
                if (gConsumedKeyReleases[index]) {
#ifdef TEST
                    traceDispatch(message, wParam, "consume", "auto-repeat-of-swallowed-hotkey");
#endif
                    return 1; // auto-repeat of a swallowed trigger
                }
            } else {
                gHeldKeys[index]  = true;
                auto const action = matchHotkey(pressed.code, keyBindingsSnapshot(), panelOpen);
                if (action != HotkeyAction::None) {
                    gConsumedKeyReleases[index] = true;
#ifdef TEST
                    // A second snapshot, only for the log: the combination that fired
                    // is what separates "no binding matched" from "the wrong one did".
                    auto const logKeys = keyBindingsSnapshot();
                    if (auto const* binding = bindingForAction(logKeys, action)) {
                        traceShortcut(hotkeyActionName(action), binding->display(), panelOpen);
                    }
#endif
                    performHotkeyAction(window, action);
#ifdef TEST
                    traceDispatch(message, wParam, "consume", "hotkey");
#endif
                    return 1;
                }
            }
        } else {
            gHeldKeys[index] = false;
            if (gConsumedKeyReleases[index]) {
                gConsumedKeyReleases[index] = false;
#ifdef TEST
                traceDispatch(message, wParam, "consume", "release-of-swallowed-hotkey");
#endif
                return 1;
            }
        }
    }

    if (!panelOpen) {
        // The release of the Esc that closed the panel: swallow it, but let ImGui
        // know the key went up (it will keep believing Esc is held otherwise).
        if (gConsumeEscapeRelease && (message == WM_KEYUP || message == WM_SYSKEYUP) && wParam == VK_ESCAPE) {
            gConsumeEscapeRelease = false;
            ImGui_ImplWin32_WndProcHandler(window, message, wParam, lParam);
#ifdef TEST
            traceDispatch(message, wParam, "consume", "escape-release-after-panel-close");
#endif
            return 1;
        }

#ifdef TEST
        traceDispatch(message, wParam, "forward", "panel-closed");
#endif
        return forwardToGame(window, message, wParam, lParam);
    }

    // Panel open ------------------------------------------------------------

    ClipCursor(nullptr);

    // F11 is a window action, not game input: if the panel ever draws wrong at the
    // current resolution, F11 must stay available.
    bool const keyMessage =
        message == WM_KEYDOWN || message == WM_SYSKEYDOWN || message == WM_KEYUP || message == WM_SYSKEYUP;
    if (keyMessage && wParam == VK_F11) {
#ifdef TEST
        traceDispatch(message, wParam, "forward", "f11-stays-available");
#endif
        return forwardToGame(window, message, wParam, lParam);
    }

    ImGui_ImplWin32_WndProcHandler(window, message, wParam, lParam);

    if (message == WM_KEYDOWN && wParam == VK_ESCAPE) {
        // Only state here: the cursor hand-back is a window-thread action and is
        // posted from setVisible(), so it runs after this dispatch returns.
        gConsumeEscapeRelease = true;
#ifdef TEST
        // Esc is the panel's built-in shortcut, not one of the four bindings; the
        // shortcut line records it like any other so the log does not show a key
        // that vanished.
        traceShortcut("ClosePanel", input::keyName(VK_ESCAPE), panelOpen);
#endif
        Overlay::getInstance().setVisible(false);
#ifdef TEST
        traceDispatch(message, wParam, "consume", "esc-closes-panel");
#endif
        return 1;
    }

    if (isMenuInputMessage(message)) {
#ifdef TEST
        traceDispatch(message, wParam, "consume", "panel-open-input");
#endif
        return consumeMenuInputMessage(window, message, wParam, lParam);
    }

#ifdef TEST
    traceDispatch(message, wParam, "forward", "panel-open-other");
#endif
    return forwardToGame(window, message, wParam, lParam);
}

// ---------------------------------------------------------------------------
// Frame timing
// ---------------------------------------------------------------------------

double nowSeconds() {
    LARGE_INTEGER counter{};
    LARGE_INTEGER frequency{};
    QueryPerformanceCounter(&counter);
    QueryPerformanceFrequency(&frequency);
    return static_cast<double>(counter.QuadPart) / static_cast<double>(frequency.QuadPart);
}

void updateFrameStats() {
    double const now = nowSeconds();
    if (gLastPresentSeconds > 0.0) {
        double const delta = now - gLastPresentSeconds;
        if (delta > 0.0 && delta < 1.0) {
            {
                std::lock_guard lock(gFrameHistoryMutex);
                gFrameHistory.push_back(static_cast<float>(delta * 1000.0));
                if (gFrameHistory.size() > 240) gFrameHistory.erase(gFrameHistory.begin());
            }
            gAccumulatedSeconds += delta;
            ++gAccumulatedFrames;
            if (gAccumulatedSeconds >= 0.5) {
                gFps.store(static_cast<double>(gAccumulatedFrames) / gAccumulatedSeconds);
                gFrameMs.store(gAccumulatedSeconds * 1000.0 / static_cast<double>(gAccumulatedFrames));
                gAccumulatedSeconds = 0.0;
                gAccumulatedFrames  = 0;
            }
        }
    }
    gLastPresentSeconds = now;
    gFrameCount.fetch_add(1, std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// ImGui init / rendering
// ---------------------------------------------------------------------------

void releaseGraphics() {
    if (gGraphicsReady) {
        ImGui_ImplDX11_Shutdown();
        gGraphicsReady = false;
    }
    if (gDeviceContext) {
        ID3D11RenderTargetView* empty{};
        gDeviceContext->OMSetRenderTargets(1, &empty, nullptr);
        gDeviceContext->ClearState();
        gDeviceContext->Flush();
    }
    if (gDevice11On12) gDevice11On12->Release();
    if (gDeviceContext) gDeviceContext->Release();
    if (gDevice) gDevice->Release();
    gDevice11On12  = nullptr;
    gDeviceContext = nullptr;
    gDevice        = nullptr;
}

// Bring ImGui up against the game's device. Note that it runs even while the panel
// is hidden: the first frame after a hotkey must be able to draw.
bool initializeGraphics(IDXGISwapChain* swapChain) {
    if (gImGuiReady.load(std::memory_order_acquire) && gGraphicsReady) return true;
    if (gShuttingDown.load(std::memory_order_acquire)) return false;

    releaseGraphics();

    if (SUCCEEDED(swapChain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&gDevice)))) {
        gDevice->GetImmediateContext(&gDeviceContext);
    } else {
        // Bedrock presents through D3D12; ImGui's DX11 backend still works through
        // a D3D11On12 device bound to the game's own direct queue.
        if (!gGameQueue) return false;

        ID3D12Device* device12{};
        if (FAILED(swapChain->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device12)))) return false;

        // Measured at 26 ms on 2026-10-23, so this is no longer worth a stage marker.
        auto const result = D3D11On12CreateDevice(
            device12,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            nullptr,
            0,
            reinterpret_cast<IUnknown**>(&gGameQueue),
            1,
            0,
            &gDevice,
            &gDeviceContext,
            nullptr
        );
        device12->Release();
        if (FAILED(result) || !gDevice) {
            releaseGraphics();
            return false;
        }
        if (FAILED(gDevice->QueryInterface(__uuidof(ID3D11On12Device), reinterpret_cast<void**>(&gDevice11On12)))) {
            releaseGraphics();
            return false;
        }
    }

    DXGI_SWAP_CHAIN_DESC description{};
    if (FAILED(swapChain->GetDesc(&description))) {
        releaseGraphics();
        return false;
    }

    auto const window = description.OutputWindow ? description.OutputWindow : findGameWindow();
    if (!window || (gWindow && window != gWindow)) {
        releaseGraphics();
        return false;
    }

    if (!gImGuiReady.load(std::memory_order_acquire)) {
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGui::StyleColorsDark();
        ImGui::GetIO().IniFilename = nullptr;
        ImGui::GetIO().LogFilename = nullptr;
        theme::loadFonts();
        if (!ImGui_ImplWin32_Init(window)) {
            ImGui::DestroyContext();
            releaseGraphics();
            return false;
        }

        gWindow = window;
        gOriginalWndProc =
            reinterpret_cast<WNDPROC>(SetWindowLongPtrW(gWindow, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(windowProc)));
        gImGuiReady.store(true, std::memory_order_release);
        ND_DEBUG("overlay: ImGui context created on window {}", static_cast<void*>(gWindow));
    }

    if (!ImGui_ImplDX11_Init(gDevice, gDeviceContext)) {
        releaseGraphics();
        return false;
    }

    gGraphicsReady = true;
    gWarmupFrames  = kWarmupFrames;
    return true;
}

// Closing discards the panel's input state; the panel is not redrawn while hidden,
// so nothing else would clean it up.
void releaseImGuiInputState() {
    auto& io = ImGui::GetIO();
    for (bool& down : io.MouseDown) down = false;
    io.MouseWheel  = 0.0f;
    io.MouseWheelH = 0.0f;
    io.MousePos    = ImVec2(-FLT_MAX, -FLT_MAX);
    io.ClearInputKeys();
}

bool toastAlive() {
    std::lock_guard lock(gToastMutex);
    auto const      now = GetTickCount64();
    if (gToastText.empty() || now >= gToastExpireAt) {
        gToastText.clear();
        gToastExpireAt = 0;
        return false;
    }
    return true;
}

void drawToasts() {
    std::string text;
    {
        std::lock_guard lock(gToastMutex);
        if (gToastText.empty()) return;
        text = gToastText;
    }

    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs
                                      | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav
                                      | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings
                                      | ImGuiWindowFlags_AlwaysAutoResize;

    auto const viewport = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(
        ImVec2(viewport.x * 0.5f, viewport.y - 84.0f * theme::scale()),
        ImGuiCond_Always,
        ImVec2(0.5f, 1.0f)
    );
    ImGui::SetNextWindowBgAlpha(0.82f);
    if (ImGui::Begin("##neurodragonToast", nullptr, kFlags)) ImGui::TextUnformatted(text.c_str());
    ImGui::End();
}

#ifdef TEST
// EXP-0240: the real-frame sequence as a barcode in the top-left corner while the FG
// recorder runs. Layout (read back by scripts/agentflow/fg_rec.py), in units of
// c = round(display height / 60): black box at (0,0) of 20c x 3c; cells x = c*(1+k),
// k = 0..17, y = c..2c, each (c-2) wide: k=0 white, k=1 black (start marker), then 16
// bits of the sequence, MSB first (white = 1). The decimal value is printed below.
void drawRecorderStamp() {
    unsigned value = 0;
    if (!fg::recorder::stamp(&value)) return;
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    float const c    = std::round(ImGui::GetIO().DisplaySize.y / 60.0f);
    ImU32 const white = IM_COL32(255, 255, 255, 255), black = IM_COL32(0, 0, 0, 255);
    draw->AddRectFilled(ImVec2(0, 0), ImVec2(20 * c, 4.2f * c), black);
    for (unsigned k = 0; k < 18; ++k) {
        bool const on = k == 0 ? true : k == 1 ? false : ((value >> (15 - (k - 2))) & 1u) != 0;
        float const x = c * (1 + k);
        draw->AddRectFilled(ImVec2(x, c), ImVec2(x + c - 2, 2 * c), on ? white : black);
    }
    char text[32];
    std::snprintf(text, sizeof(text), "R %u", value);
    draw->AddText(nullptr, c * 1.1f, ImVec2(c, 2.4f * c), white, text);
}
#endif

void drawFrame(ID3D11RenderTargetView* target) {
    gDeviceContext->OMSetRenderTargets(1, &target, nullptr);

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();

    // Theme must be applied after NewFrame and before the first window: apply()
    // only reacts to viewport/scale changes, so this is cheap.
    theme::apply(ImGui::GetIO().DisplaySize);

    if (Overlay::getInstance().isVisible()) menu::render();
    drawToasts();
#ifdef TEST
    drawRecorderStamp();
#endif

    ImGui::Render();
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

    ID3D11RenderTargetView* empty{};
    gDeviceContext->OMSetRenderTargets(1, &empty, nullptr);
}

// The chat line carries the written file's path, and the screenshot code keeps
// paths as UTF-16 (WIC wants that) while everything player-facing is UTF-8.
std::string toUtf8(std::wstring const& wide) {
    if (wide.empty()) return {};
    int const length = static_cast<int>(wide.size());
    int const size = ::WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), length, nullptr, 0, nullptr, nullptr);
    if (size <= 0) return {};
    std::string utf8(static_cast<size_t>(size), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), length, utf8.data(), size, nullptr, nullptr);
    return utf8;
}

// What the screenshot key tells the player. The path is part of it: "saved" alone
// does not say where, and latest.log is not a place a player looks.
void notifyScreenshot(std::wstring const& path) {
    if (path.empty()) {
        notice::chat("ui.toast.shotFailed"_tr());
        return;
    }
    notice::chat("ui.toast.shotSaved"_tr(toUtf8(path)));
}

void drawOnSwapChain(IDXGISwapChain* swapChain, bool screenshot) {
    ID3D11Texture2D* backBuffer{};
    if (FAILED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backBuffer)))) return;

    // Capture before anything of ours is drawn, so the file is the game's finished
    // frame (docs/K §2.2 ②). The chat line is the only feedback the key has: the
    // encode itself runs on a worker thread.
    if (screenshot) {
        auto const path = screenshot::save(gDevice, gDeviceContext, backBuffer, gScreenshotDirectory);
        notifyScreenshot(path);
    }

    ID3D11RenderTargetView* target{};
    auto const              result = gDevice->CreateRenderTargetView(backBuffer, nullptr, &target);
    backBuffer->Release();
    if (SUCCEEDED(result) && target) {
        drawFrame(target);
        target->Release();
    }
}

// Bedrock's case: wrap the current flip-model back buffer for D3D11 use.
void drawOnWrappedBackBuffer(IDXGISwapChain* swapChain, bool screenshot) {
    UINT             index{};
    IDXGISwapChain3* swapChain3{};
    if (SUCCEEDED(swapChain->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void**>(&swapChain3)))) {
        index = swapChain3->GetCurrentBackBufferIndex();
        swapChain3->Release();
    }

    ID3D12Resource* backBuffer{};
    if (FAILED(swapChain->GetBuffer(index, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&backBuffer)))) return;

    ID3D11Resource*      wrappedBuffer{};
    D3D11_RESOURCE_FLAGS resourceFlags{D3D11_BIND_RENDER_TARGET};
    auto const           wrapResult = gDevice11On12->CreateWrappedResource(
        backBuffer,
        &resourceFlags,
        D3D12_RESOURCE_STATE_PRESENT,
        D3D12_RESOURCE_STATE_PRESENT,
        __uuidof(ID3D11Resource),
        reinterpret_cast<void**>(&wrappedBuffer)
    );
    backBuffer->Release();
    if (FAILED(wrapResult) || !wrappedBuffer) return;

    ID3D11RenderTargetView* target{};
    if (SUCCEEDED(gDevice->CreateRenderTargetView(wrappedBuffer, nullptr, &target)) && target) {
        gDevice11On12->AcquireWrappedResources(&wrappedBuffer, 1);
        if (screenshot) {
            ID3D11Texture2D* frame = nullptr;
            if (SUCCEEDED(wrappedBuffer->QueryInterface(
                    __uuidof(ID3D11Texture2D),
                    reinterpret_cast<void**>(&frame)
                ))
                && frame) {
                auto const path = screenshot::save(gDevice, gDeviceContext, frame, gScreenshotDirectory);
                notifyScreenshot(path);
                frame->Release();
            } else {
                notice::chat("ui.toast.shotFailed"_tr());
            }
        }
        drawFrame(target);
        gDevice11On12->ReleaseWrappedResources(&wrappedBuffer, 1);
        gDeviceContext->Flush();
        target->Release();
    }
    wrappedBuffer->Release();
}

void render(IDXGISwapChain* swapChain) {
    if (gShuttingDown.load(std::memory_order_acquire)) return;
    // Present can be called from more than one thread; one frame at a time.
    if (gRendering.exchange(true, std::memory_order_acq_rel)) return;
    struct RenderingReset {
        ~RenderingReset() { gRendering.store(false, std::memory_order_release); }
    } renderingReset;

    updateFrameStats();

    std::lock_guard lock(gResourceMutex);
    if (!initializeGraphics(swapChain)) return;

    bool const visible = Overlay::getInstance().isVisible();

    // Consumed here (not in the window proc): the render thread is the one that can
    // read the back buffer, and doing it before drawFrame keeps the panel out of
    // the file.
    bool const screenshot = gScreenshotRequested.exchange(false, std::memory_order_acq_rel);

    if (gVisibleLastFrame && !visible) releaseImGuiInputState();
    gVisibleLastFrame = visible;

    // Panel hidden and nothing to show: no ImGui frame at all (except the warm-up
    // frames that pay for the font atlas, and a screenshot request, which must not
    // be dropped just because the panel is closed).
    if (gWarmupFrames > 0) {
        --gWarmupFrames;
#ifdef TEST
    } else if (unsigned stampValue = 0; !visible && !toastAlive() && !screenshot && !fg::recorder::stamp(&stampValue)) {
#else
    } else if (!visible && !toastAlive() && !screenshot) {
#endif
        return;
    }

    ImGui::GetIO().MouseDrawCursor = visible;
    if (visible) ClipCursor(nullptr);

    // The first frame here rasterises the font atlas and uploads its texture. That
    // measured 16 ms on 2026-10-23, so no stage marker: start-up's one large stall is
    // the temporary objects in hookSwapChainEntryPoints(), which has its own stage.
    if (gDevice11On12) {
        drawOnWrappedBackBuffer(swapChain, screenshot);
    } else {
        drawOnSwapChain(swapChain, screenshot);
    }
}

// ---------------------------------------------------------------------------
// Hook install / remove
// ---------------------------------------------------------------------------

HRESULT __stdcall presentHook(IDXGISwapChain* swapChain, UINT interval, UINT flags);
HRESULT __stdcall
present1Hook(IDXGISwapChain1* swapChain, UINT interval, UINT flags, DXGI_PRESENT_PARAMETERS const* parameters);
HRESULT __stdcall
resizeBuffersHook(IDXGISwapChain* swapChain, UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags);
HRESULT __stdcall resizeBuffers1Hook(
    IDXGISwapChain3* swapChain,
    UINT             count,
    UINT             width,
    UINT             height,
    DXGI_FORMAT      format,
    UINT             flags,
    UINT const*      creationNodeMask,
    IUnknown* const* presentQueue
);
void __stdcall executeCommandListsHook(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists);

bool installHook(void* target, void* detour, void** original) {
    return target && MH_CreateHook(target, detour, original) == MH_OK && MH_EnableHook(target) == MH_OK;
}

void removeHook(void*& target) {
    if (!target) return;
    MH_DisableHook(target);
    MH_RemoveHook(target);
    target = nullptr;
}

// A window of our own, used only as the output of the throw-away swap chain that
// exists to hand us the DXGI vtable slots. Never shown, never presented: a hidden 8x8
// popup never enters DWM's composition path.
constexpr wchar_t kDummyWindowClass[] = L"NeuroDragonTempSwapChainWindow";

class DummyWindow {
public:
    DummyWindow() {
        static std::once_flag registered;
        std::call_once(registered, [] {
            WNDCLASSEXW description{};
            description.cbSize        = sizeof(description);
            description.lpfnWndProc   = DefWindowProcW;
            description.hInstance     = GetModuleHandleW(nullptr);
            description.lpszClassName = kDummyWindowClass;
            RegisterClassExW(&description);
        });
        window_ = CreateWindowExW(
            WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            kDummyWindowClass,
            L"",
            WS_POPUP,
            0,
            0,
            8,
            8,
            nullptr,
            nullptr,
            GetModuleHandleW(nullptr),
            nullptr
        );
    }

    ~DummyWindow() {
        if (window_) DestroyWindow(window_);
    }

    DummyWindow(DummyWindow const&)            = delete;
    DummyWindow& operator=(DummyWindow const&) = delete;

    [[nodiscard]] HWND get() const { return window_; }

private:
    HWND window_{};
};

// The throw-away D3D11 device and swap chain used only when D3D12 is unavailable.
// Kept in one place so the objects are released in the right order.
struct TempSwapChain {
    ID3D11Device*        device{};
    ID3D11DeviceContext* context{};
    IDXGISwapChain*      swapChain{};

    TempSwapChain() = default;
    ~TempSwapChain() { release(); }
    TempSwapChain(TempSwapChain const&)            = delete;
    TempSwapChain& operator=(TempSwapChain const&) = delete;

    void release() {
        if (swapChain) swapChain->Release();
        if (context) context->Release();
        if (device) device->Release();
        swapChain = nullptr;
        context   = nullptr;
        device    = nullptr;
    }
};

bool createTempSwapChain(HWND outputWindow, TempSwapChain& temp) {
    RECT clientRect{};
    if (!GetClientRect(outputWindow, &clientRect)) return false;

    // The client area can still be 0x0 right after window creation; a swap chain of
    // that size fails to create, so fall back to a minimum.
    auto const width  = static_cast<UINT>(std::max<LONG>(clientRect.right - clientRect.left, 8));
    auto const height = static_cast<UINT>(std::max<LONG>(clientRect.bottom - clientRect.top, 8));

    D3D_FEATURE_LEVEL featureLevels[]{D3D_FEATURE_LEVEL_11_0};

    auto const deviceResult = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        0,
        featureLevels,
        1,
        D3D11_SDK_VERSION,
        &temp.device,
        nullptr,
        &temp.context
    );
    if (FAILED(deviceResult) || !temp.device) {
        temp.release();
        return false;
    }

    DXGI_SWAP_CHAIN_DESC description{};
    description.BufferCount       = 1;
    description.BufferDesc.Width  = width;
    description.BufferDesc.Height = height;
    description.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.BufferUsage       = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    description.OutputWindow      = outputWindow;
    description.SampleDesc.Count  = 1;
    description.Windowed          = TRUE;
    description.SwapEffect        = DXGI_SWAP_EFFECT_DISCARD;

    IDXGIFactory1* factory{};
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) || !factory) {
        temp.release();
        return false;
    }

    auto const chainResult = factory->CreateSwapChain(temp.device, &description, &temp.swapChain);
    factory->Release();
    if (FAILED(chainResult) || !temp.swapChain) {
        temp.release();
        return false;
    }
    return true;
}

// The throw-away D3D12 device + direct queue. Kept alive while the flip chain below
// and the ExecuteCommandLists hook need them, then released in order.
struct TempD3D12 {
    ID3D12Device*       device{};
    ID3D12CommandQueue* queue{};

    TempD3D12() = default;
    ~TempD3D12() { release(); }
    TempD3D12(TempD3D12 const&)            = delete;
    TempD3D12& operator=(TempD3D12 const&) = delete;

    void release() {
        if (queue) queue->Release();
        if (device) device->Release();
        queue  = nullptr;
        device = nullptr;
    }
};

bool createTempD3D12(TempD3D12& temp) {
    auto const result = D3D12CreateDevice(
        nullptr,
        D3D_FEATURE_LEVEL_11_0,
        __uuidof(ID3D12Device),
        reinterpret_cast<void**>(&temp.device)
    );
    if (FAILED(result) || !temp.device) {
        temp.release();
        return false;
    }

    D3D12_COMMAND_QUEUE_DESC description{};
    description.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(temp.device->CreateCommandQueue(
            &description,
            __uuidof(ID3D12CommandQueue),
            reinterpret_cast<void**>(&temp.queue)
        ))
        || !temp.queue) {
        temp.release();
        return false;
    }
    return true;
}

// The game's D3D12 direct queue is what D3D11On12CreateDevice needs; the vtable of
// our throw-away queue is enough to hook it.
bool hookCommandQueue(TempD3D12& temp) {
    if (gOriginalExecuteCommandLists) return true;
    gExecuteCommandListsTarget = (*reinterpret_cast<void***>(temp.queue))[kExecuteCommandListsVtableIndex];
    return installHook(
        gExecuteCommandListsTarget,
        reinterpret_cast<void*>(executeCommandListsHook),
        reinterpret_cast<void**>(&gOriginalExecuteCommandLists)
    );
}

// A flip-model chain on our hidden window, only ever read for the IDXGISwapChain
// vtable slots. Same chain class the game presents with, and - unlike the D3D11
// bitblt chain this replaced - creating and releasing it is free in this process.
bool createTempFlipChain(ID3D12CommandQueue* queue, HWND outputWindow, IDXGISwapChain** chain) {
    IDXGIFactory2* factory{};
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory))) || !factory) {
        return false;
    }

    DXGI_SWAP_CHAIN_DESC1 description{};
    description.Width            = 8;
    description.Height           = 8;
    description.Format           = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.BufferUsage      = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    description.BufferCount      = 2;
    description.SampleDesc.Count = 1;
    description.SwapEffect       = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    IDXGISwapChain1* swapChain1{};
    auto const       result =
        factory->CreateSwapChainForHwnd(queue, outputWindow, &description, nullptr, nullptr, &swapChain1);
    factory->Release();
    if (FAILED(result) || !swapChain1) return false;
    *chain = swapChain1;
    return true;
}

// The five entry points taken from a live chain. Both the D3D12 primary path and the
// D3D11 fallback feed this, so whatever the source, the hooked behaviour is the same.
bool installSwapChainHooks(IDXGISwapChain* swapChain) {
    if (gOriginalPresent && gOriginalPresent1 && gOriginalResizeBuffers && gOriginalResizeBuffers1) return true;

    auto** vtable = *reinterpret_cast<void***>(swapChain);
    bool   ok     = installHook(
                  vtable[kPresentVtableIndex],
                  reinterpret_cast<void*>(presentHook),
                  reinterpret_cast<void**>(&gOriginalPresent)
              )
           && installHook(
                  vtable[kResizeBuffersVtableIndex],
                  reinterpret_cast<void*>(resizeBuffersHook),
                  reinterpret_cast<void**>(&gOriginalResizeBuffers)
           );
    gPresentTarget       = vtable[kPresentVtableIndex];
    gResizeBuffersTarget = vtable[kResizeBuffersVtableIndex];

    IDXGISwapChain1* swapChain1{};
    if (SUCCEEDED(swapChain->QueryInterface(__uuidof(IDXGISwapChain1), reinterpret_cast<void**>(&swapChain1)))) {
        gPresent1Target = (*reinterpret_cast<void***>(swapChain1))[kPresent1VtableIndex];
        ok              = installHook(
                 gPresent1Target,
                 reinterpret_cast<void*>(present1Hook),
                 reinterpret_cast<void**>(&gOriginalPresent1)
             )
          && ok;
        swapChain1->Release();
    }

    IDXGISwapChain3* swapChain3{};
    if (SUCCEEDED(swapChain->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void**>(&swapChain3)))) {
        gResizeBuffers1Target = (*reinterpret_cast<void***>(swapChain3))[kResizeBuffers1VtableIndex];
        ok                    = installHook(
                 gResizeBuffers1Target,
                 reinterpret_cast<void*>(resizeBuffers1Hook),
                 reinterpret_cast<void**>(&gOriginalResizeBuffers1)
             )
          && ok;
        swapChain3->Release();
    }
    return ok;
}

bool hookSwapChainEntryPoints(HWND gameWindow) {
    // The five DXGI entry points come from a throw-away chain. Measured 2026-10-23,
    // when that chain was a D3D11 device + bitblt chain: device 112 ms, chain 25 ms,
    // hooks 232 ms - yet the step read 3861 ms (and 3519 / 4869 ms in two earlier
    // runs). What cost the seconds was the *teardown* of those temporary D3D11
    // objects, which sits in this same scope. A D3D12 device + queue costs 0-123 ms
    // to create and 62 ms for chain+device+queue release, and the queue is needed for
    // the ExecuteCommandLists hook anyway, so the vtable now comes from a flip chain
    // on a hidden window: the step is 375 ms, 217 ms of it MinHook's thread
    // suspension. No stage pair of its own - the caller's "installing the in-game
    // panel" marker covers it since 2026-10-23. The D3D11 chain stays only as the
    // fallback.
    DummyWindow output{};

    TempD3D12 d3d12{};
    if (createTempD3D12(d3d12)) {
        if (!hookCommandQueue(d3d12)) {
            logger().warn("overlay: D3D12 queue hook failed; D3D11On12 rendering may be unavailable");
        }

        IDXGISwapChain* chain{};
        if (output.get() && createTempFlipChain(d3d12.queue, output.get(), &chain)) {
            bool const ok = installSwapChainHooks(chain);
            chain->Release();
            d3d12.release();
            return ok;
        }
        d3d12.release();
    }

    // Fallback: a D3D11 device plus a bitblt chain. Its teardown is what made this
    // step cost seconds on 2026-10-23, so it only runs when D3D12 or the hidden flip
    // chain is unavailable.
    TempSwapChain temp{};
    bool const    onOwnWindow = output.get() && createTempSwapChain(output.get(), temp);
    if (!onOwnWindow && (!gameWindow || !createTempSwapChain(gameWindow, temp))) {
        logger().warn("overlay: temporary swap chain creation failed; retry on the next frame");
        return false;
    }

    bool const ok = installSwapChainHooks(temp.swapChain);
    temp.release();
    return ok;
}

// ---------------------------------------------------------------------------
// Hook bodies
// ---------------------------------------------------------------------------

// EXP-0078: a fullscreen transition can resize the chain inside DXGI, i.e. without
// calling the ResizeBuffers we hook. Logging the description whenever it changes is
// what tells "our hook ran and failed" from "the chain changed behind our hook".
void logSwapChainChange(IDXGISwapChain* swapChain) {
    DXGI_SWAP_CHAIN_DESC desc{};
    if (FAILED(swapChain->GetDesc(&desc))) {
        return;
    }
    static UINT lastBuffers = 0,
                lastWidth   = 0,
                lastHeight  = 0,
                lastFlags   = 0;
    if (desc.BufferCount == lastBuffers && desc.BufferDesc.Width == lastWidth
        && desc.BufferDesc.Height == lastHeight && desc.Flags == lastFlags) {
        return;
    }
    lastBuffers = desc.BufferCount;
    lastWidth   = desc.BufferDesc.Width;
    lastHeight  = desc.BufferDesc.Height;
    lastFlags   = desc.Flags;
    ND_DEBUG(
        "[vv] chain: now buffers={} {}x{} fmt={} flags=0x{:x} effect={} usage=0x{:x}",
        desc.BufferCount,
        desc.BufferDesc.Width,
        desc.BufferDesc.Height,
        static_cast<unsigned>(desc.BufferDesc.Format),
        desc.Flags,
        static_cast<unsigned>(desc.SwapEffect),
        desc.BufferUsage
    );
}

thread_local bool gRenderedForFg = false;

HRESULT __stdcall presentHook(IDXGISwapChain* swapChain, UINT interval, UINT flags) {
    logSwapChainChange(swapChain);
    // The panel draws on the back buffer here. F2's frame inputs are NOT submitted here:
    // this Present is Streamline's proxy, i.e. already inside SL's present path, which is
    // too late for slSetConstants/slSetTagForFrame. fg::inputs::presentFrame() runs at
    // the engine's $flip entry, before the proxy (fg/Flip.cpp).
    if (!consumeRenderedForFg()) {
        probe::vv::noteSwapChain(swapChain);
        probe::vv::onPresent();
        render(swapChain);
    }
    return gOriginalPresent(swapChain, interval, flags);
}

HRESULT __stdcall
present1Hook(IDXGISwapChain1* swapChain, UINT interval, UINT flags, DXGI_PRESENT_PARAMETERS const* parameters) {
    // Same order as presentHook: the chain's size/buffers feed the hudless cut.
    if (!consumeRenderedForFg()) {
        probe::vv::noteSwapChain(swapChain);
        probe::vv::onPresent();
        render(static_cast<IDXGISwapChain*>(swapChain));
    }
    return gOriginalPresent1(swapChain, interval, flags, parameters);
}

// EXP-0078: a resize either succeeds or fails for a reason the engine only notices
// one frame later ("Unable Initialize. FAILED 0x887a0001" and then abort). The
// request, the chain's original description and the buffers' reference counts are
// what separate "DXGI refused because someone still holds a buffer" from "DXGI
// refused because the request does not match the chain" from "the resize worked".
void logResizeRequest(char const* which, IDXGISwapChain* swapChain, UINT count, UINT width, UINT height,
                      DXGI_FORMAT format, UINT flags) {
    DXGI_SWAP_CHAIN_DESC desc{};
    if (SUCCEEDED(swapChain->GetDesc(&desc))) {
        ND_DEBUG(
            "[vv] resize: {} req buffers={} {}x{} fmt={} flags=0x{:x} | chain buffers={} {}x{} fmt={} flags=0x{:x} effect={} usage=0x{:x}",
            which,
            count,
            width,
            height,
            static_cast<unsigned>(format),
            flags,
            desc.BufferCount,
            desc.BufferDesc.Width,
            desc.BufferDesc.Height,
            static_cast<unsigned>(desc.BufferDesc.Format),
            desc.Flags,
            static_cast<unsigned>(desc.SwapEffect),
            desc.BufferUsage
        );
    } else {
        ND_DEBUG(
            "[vv] resize: {} req buffers={} {}x{} fmt={} flags=0x{:x} | GetDesc failed",
            which,
            count,
            width,
            height,
            static_cast<unsigned>(format),
            flags
        );
    }
}

// Two temporary references are ours (GetBuffer + AddRef), so what is printed is what
// everybody else holds: ResizeBuffers answers DXGI_ERROR_INVALID_CALL for any
// non-zero value here.
void logBackBufferRefs(char const* when, IDXGISwapChain* swapChain) {
    for (UINT i = 0; i < 4; ++i) {
        ID3D12Resource* buffer = nullptr;
        if (FAILED(swapChain->GetBuffer(i, IID_PPV_ARGS(&buffer))) || !buffer) {
            break;
        }
        unsigned const held = buffer->AddRef();
        buffer->Release();
        buffer->Release();
        ND_DEBUG("[vv] resize: {} back buffer {} other refs={}", when, i, held >= 2 ? held - 2 : 0);
    }
}

// A chain created with ALLOW_TEARING rejects a resize whose flags do not contain it
// (DXGI_ERROR_INVALID_CALL). The game's resize still uses its original 0x42; the
// flag was added by the FG factory hook at creation, so it has to be added here too.
UINT withTearingFlag(IDXGISwapChain* swapChain, UINT flags) {
    DXGI_SWAP_CHAIN_DESC desc{};
    if (SUCCEEDED(swapChain->GetDesc(&desc)) && (desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING)) {
        flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    }
    return flags;
}

HRESULT __stdcall
resizeBuffersHook(IDXGISwapChain* swapChain, UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags) {
    // Before anything of ours runs: if the reference is already here, the holder is
    // the steady-state per-frame code, not this hook.
    logBackBufferRefs("entry", swapChain);
    std::unique_lock lock(gResourceMutex);
    // F2: the input snapshots name textures of the graph that is about to be rebuilt, and
    // the cached DLSS-G fence belongs to frames that are gone. Invalidate before anything
    // of ours is released, not after.
    fg::inputs::invalidate("resize");
    fg::hudless::invalidate("resize");
    // The probe holds references into the old render graph; release them before
    // ResizeBuffers or the engine aborts on its failure (2026-10-25 03:14).
    probe::vv::onSwapChainResize();
    // ResizeBuffers requires every reference to the old back buffers to be gone.
    releaseGraphics();
    lock.unlock();
    flags = withTearingFlag(swapChain, flags);
    logResizeRequest("ResizeBuffers", swapChain, count, width, height, format, flags);
    logBackBufferRefs("forward", swapChain);
    HRESULT const result = gOriginalResizeBuffers(swapChain, count, width, height, format, flags);
    ND_DEBUG("[vv] resize: ResizeBuffers -> hr=0x{:08X}", static_cast<unsigned>(result));
    return result;
}

HRESULT __stdcall resizeBuffers1Hook(
    IDXGISwapChain3* swapChain,
    UINT             count,
    UINT             width,
    UINT             height,
    DXGI_FORMAT      format,
    UINT             flags,
    UINT const*      creationNodeMask,
    IUnknown* const* presentQueue
) {
    logBackBufferRefs("entry", swapChain);
    std::unique_lock lock(gResourceMutex);
    fg::inputs::invalidate("resize");
    fg::hudless::invalidate("resize");
    probe::vv::onSwapChainResize();
    releaseGraphics();
    lock.unlock();
    flags = withTearingFlag(swapChain, flags);
    logResizeRequest("ResizeBuffers1", swapChain, count, width, height, format, flags);
    ND_DEBUG(
        "[vv] resize: ResizeBuffers1 nodeMask={:#x} presentQueue={:#x}",
        creationNodeMask ? *creationNodeMask : 0u,
        reinterpret_cast<std::uintptr_t>(presentQueue)
    );
    logBackBufferRefs("forward", swapChain);
    HRESULT const result =
        gOriginalResizeBuffers1(swapChain, count, width, height, format, flags, creationNodeMask, presentQueue);
    ND_DEBUG("[vv] resize: ResizeBuffers1 -> hr=0x{:08X}", static_cast<unsigned>(result));
    return result;
}

void __stdcall executeCommandListsHook(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists) {
    if (gShuttingDown.load(std::memory_order_acquire)) {
        gOriginalExecuteCommandLists(queue, count, lists);
        return;
    }
    if (!gGameQueue && queue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        std::lock_guard lock(gResourceMutex);
        if (!gGameQueue) {
            gGameQueue = queue;
            gGameQueue->AddRef();
        }
    }
    probe::vv::setGameQueue(queue);
    unsigned const preUiSplit = probe::vv::onExecuteCommandLists(reinterpret_cast<void* const*>(lists), count);
    static std::atomic<unsigned> fgEntryLogs{0};
    if (count > 8 && probe::vv::worldLoaded() && fgEntryLogs.fetch_add(1, std::memory_order_relaxed) < 20) {
        ND_DEBUG("[fg] submit split={}/{} world=1", preUiSplit, count);
    }

    // Product injection (docs/specs/vv.md §35.2): cut the engine's single per-frame
    // submission at the list that wrote this frame's arg10 into "prefix + our DLSS
    // write + suffix" on the same queue. The order of the three calls is the frame's
    // order - a command queue executes submissions in the order they arrive - so our
    // list runs after TAAU's writer and before whatever consumes arg10 downstream.
    // Off by default; prepare() returns 0 and the call below forwards everything
    // unchanged. It also returns 0 for every submission that must not be cut (not the
    // engine's direct queue, no arg10 writer in this frame, previous injection still busy).
    unsigned const injectSplit =
        probe::vv::inject::prepare(queue, count, reinterpret_cast<void* const*>(lists));
    // F2: the injected list is about to rewrite the shared Depth/MV textures. If DLSS-G
    // reported an input fence with a non-zero value, the queue takes a GPU wait before
    // any of this frame's lists are submitted (null/0 = no-op).
    if (injectSplit) {
        fg::inputs::awaitInputsFence(queue);
    }
    // F0-b: the hudless copy is a *second* cut (after the display write, before UI), so
    // it is recorded independently of the arg10 injection. Both lists can be submitted
    // in one frame: [0..a) inject [a..b) copy [b..end). It declines outside a world.
    unsigned const copySplit = fg::hudless::prepare(queue, count, reinterpret_cast<void* const*>(lists), preUiSplit);

    if ((injectSplit || copySplit) && injectSplit <= count && copySplit <= count) {
        ID3D12CommandList* const injectList =
            injectSplit ? static_cast<ID3D12CommandList*>(probe::vv::inject::list()) : nullptr;
        ID3D12CommandList* const copyList =
            copySplit ? static_cast<ID3D12CommandList*>(fg::hudless::list()) : nullptr;
        if ((!injectSplit || injectList) && (!copySplit || copyList)) {
            if (injectSplit && copySplit && injectSplit != copySplit) {
                unsigned const     first     = injectSplit < copySplit ? injectSplit : copySplit;
                unsigned const     second    = injectSplit < copySplit ? copySplit : injectSplit;
                ID3D12CommandList* firstList = injectSplit < copySplit ? injectList : copyList;
                ID3D12CommandList* secondList = injectSplit < copySplit ? copyList : injectList;
                gOriginalExecuteCommandLists(queue, first, lists);
                gOriginalExecuteCommandLists(queue, 1, &firstList);
                gOriginalExecuteCommandLists(queue, second - first, lists + first);
                gOriginalExecuteCommandLists(queue, 1, &secondList);
                if (count > second) {
                    gOriginalExecuteCommandLists(queue, count - second, lists + second);
                }
            } else if (injectSplit && copySplit) {
                gOriginalExecuteCommandLists(queue, injectSplit, lists);
                gOriginalExecuteCommandLists(queue, 1, &injectList);
                gOriginalExecuteCommandLists(queue, 1, &copyList);
                if (count > injectSplit) {
                    gOriginalExecuteCommandLists(queue, count - injectSplit, lists + injectSplit);
                }
            } else if (injectSplit) {
                gOriginalExecuteCommandLists(queue, injectSplit, lists);
                gOriginalExecuteCommandLists(queue, 1, &injectList);
                if (count > injectSplit) {
                    gOriginalExecuteCommandLists(queue, count - injectSplit, lists + injectSplit);
                }
            } else {
                gOriginalExecuteCommandLists(queue, copySplit, lists);
                gOriginalExecuteCommandLists(queue, 1, &copyList);
                if (count > copySplit) {
                    gOriginalExecuteCommandLists(queue, count - copySplit, lists + copySplit);
                }
            }
            if (injectSplit) probe::vv::inject::submitted();
            if (copySplit) fg::hudless::submitted();
            return;
        }
    }
    gOriginalExecuteCommandLists(queue, count, lists);
}

} // namespace

// ---------------------------------------------------------------------------
// Overlay
// ---------------------------------------------------------------------------

void* overlayGameQueue() { return gGameQueue; }

void renderForFg(void* swapChain) {
    render(static_cast<IDXGISwapChain*>(swapChain));
    gRenderedForFg = true;
}

bool consumeRenderedForFg() {
    bool const rendered = gRenderedForFg;
    gRenderedForFg      = false;
    return rendered;
}

Overlay& Overlay::getInstance() {
    static Overlay instance;
    return instance;
}

bool Overlay::install() {
    if (gInstalled.load(std::memory_order_acquire)) return true;

    auto const window = findGameWindow();
    if (!window) {
        logger().warn("overlay: game window not found yet; will retry");
        return false;
    }

    // Everything below creates D3D devices and patches entry points: 523 ms in the
    // 2026-10-23 log, 375 ms of it the temporary objects in
    // hookSwapChainEntryPoints(), which has its own (nested) stage pair - down from
    // 3774 ms before that step stopped destroying a temporary D3D11 device.
    log::Stage stage{"log.stage.overlay"};

    auto const status = MH_Initialize();
    if (status != MH_OK && status != MH_ERROR_ALREADY_INITIALIZED) {
        logger().error("overlay: MinHook initialization failed ({})", static_cast<int>(status));
        stage.markFailed();
        return false;
    }

    gShuttingDown.store(false, std::memory_order_release);

    // The hotkeys come from config.json, which was imported during load().
    refreshKeys();

    // This also installs the D3D12 command-queue hook: both need the same temporary
    // device and queue, so they are created once inside that step.
    if (!hookSwapChainEntryPoints(window)) {
        logger().warn("overlay: DXGI hooks could not be installed; will retry");
        stage.markFailed();
        uninstall();
        return false;
    }

    auto const guard = installInputGuard();
    if (!guard.mouseHookInstalled) logger().warn("overlay: mouse input guard failed");
    if (!guard.keyDownHookInstalled) logger().warn("overlay: key-down guard failed");
    if (!guard.keyUpHookInstalled) logger().warn("overlay: key-up guard failed");
#ifdef TEST
    if (!guard.textInputHookInstalled) logger().warn("overlay: text-input trace hook failed");
#endif

    gInstalled.store(true, std::memory_order_release);
    if (auto const toggle = keyBindingsSnapshot().toggle; toggle.empty()) {
        ND_DEBUG("overlay: ready (no panel hotkey bound)");
    } else {
        ND_DEBUG("overlay: ready ({} opens the panel)", toggle.display());
    }
    return true;
}

bool Overlay::isInstalled() const { return gInstalled.load(std::memory_order_acquire); }

void Overlay::uninstall() {
    bool const wasInstalled = gInstalled.load(std::memory_order_acquire);

    // Persist whatever the panel left unsaved before tearing anything down.
    if (gVisible.load(std::memory_order_acquire)) menu::onClosed();

    gShuttingDown.store(true, std::memory_order_release);
    gVisible.store(false, std::memory_order_release);
    ClipCursor(nullptr);
    cancelKeyCapture();

    // Keep the command-queue hook and trampoline alive: a render thread may still be
    // inside it. gShuttingDown turns every later submission into a pass-through.
    removeHook(gResizeBuffers1Target);
    removeHook(gPresent1Target);
    removeHook(gResizeBuffersTarget);
    removeHook(gPresentTarget);

    if (gOriginalWndProc && gWindow && IsWindow(gWindow)) {
        SetWindowLongPtrW(gWindow, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(gOriginalWndProc));
    }
    gOriginalWndProc = nullptr;

    uninstallInputGuard();

    {
        std::lock_guard lock(gResourceMutex);
        releaseGraphics();
        if (gImGuiReady.load(std::memory_order_acquire)) {
            ImGui_ImplWin32_Shutdown();
            theme::reset();
            ImGui::DestroyContext();
            gImGuiReady.store(false, std::memory_order_release);
        }
        if (gGameQueue) {
            gGameQueue->Release();
            gGameQueue = nullptr;
        }
    }

    {
        std::lock_guard lock(gToastMutex);
        gToastText.clear();
        gToastExpireAt = 0;
    }

    gWindow               = nullptr;
    gVisibleLastFrame     = false;
    gConsumeEscapeRelease = false;
    gHeldKeys.fill(false);
    gConsumedKeyReleases.fill(false);
    gScreenshotRequested.store(false, std::memory_order_release);
    screenshot::releaseCache();
    gGameKeysDown.fill(false);
    gGameMouseButtonsDown.fill(false);

    gInstalled.store(false, std::memory_order_release);
    if (wasInstalled) ND_DEBUG("overlay: uninstalled");
}

bool Overlay::isVisible() const { return gVisible.load(std::memory_order_acquire); }

void Overlay::setVisible(bool visible) {
    if (gVisible.exchange(visible, std::memory_order_acq_rel) == visible) return;

#ifdef TEST
    // Only real transitions reach here, so this is one line per open/close and the
    // tick matches the shortcut line that caused it.
    logger().debug("[input] t={} panel visible={}", GetTickCount64(), visible ? 1 : 0);
#endif

    if (visible) menu::onOpened();
    else menu::onClosed();

    // A capture cannot outlive the panel: nothing would ever poll its result.
    if (!visible) cancelKeyCapture();

    // Keep owning the input for a short moment after either transition, so the key
    // that triggered it never leaks into the game.
    setOverlayInputCapture(visible);

    if (!visible && gWindow) {
        // Hand the cursor back on the window thread; doing it here would re-enter
        // the input system from inside a message dispatch.
        PostMessageW(gWindow, kMsgRestoreGameMouse, 0, 0);
    }
}

void Overlay::toggle() { setVisible(!isVisible()); }

void Overlay::notify(std::string message) {
    if (message.empty()) return;
    std::lock_guard lock(gToastMutex);
    gToastText     = std::move(message);
    gToastExpireAt = GetTickCount64() + kToastLifetimeMs;
}

void Overlay::setScreenshotDirectory(std::wstring directory) { gScreenshotDirectory = std::move(directory); }

// ---------------------------------------------------------------------------
// Hotkeys / rebinding
// ---------------------------------------------------------------------------

input::KeyBind defaultKeys(Hotkey hotkey) {
    int fallback = config::kDefaultOpenKey;
    switch (hotkey) {
    case Hotkey::Panel:
        fallback = config::kDefaultOpenKey;
        break;
    case Hotkey::NrToggle:
        fallback = config::kDefaultNrKey;
        break;
    case Hotkey::NrReset:
        fallback = config::kDefaultResetKey;
        break;
    case Hotkey::Screenshot:
        fallback = config::kDefaultScreenshotKey;
        break;
    }
    return input::KeyBind::make({fallback}).value_or(input::KeyBind{});
}

input::KeyBind parseKeys(std::vector<int> const& keys, int fallback) {
    if (keys.empty()) return input::KeyBind{}; // deliberately unbound
    if (auto parsed = input::KeyBind::make(keys)) return *parsed;
    // Garbage in a hand-edited config must not leave a binding that can never fire.
    return input::KeyBind::make({fallback}).value_or(input::KeyBind{});
}

input::KeyBind parsePanelKeys(std::vector<int> const& keys) {
    // Empty included: there is no second way to open the panel, so "unbound" is not
    // a usable state here.
    return input::KeyBind::make(keys).value_or(defaultKeys(Hotkey::Panel));
}

void Overlay::refreshKeys() {
    KeyBindings keys{
        parsePanelKeys(config::get().ui.openKeys),
        parseKeys(config::get().ui.nrKeys, config::kDefaultNrKey),
        parseKeys(config::get().ui.resetKeys, config::kDefaultResetKey),
        parseKeys(config::get().ui.screenshotKeys, config::kDefaultScreenshotKey),
    };

    std::lock_guard lock(gKeysMutex);
    gKeys = std::move(keys);
}

void Overlay::beginKeyCapture() {
    {
        std::lock_guard lock(gCaptureMutex);
        gCapturedKeys.reset();
        clearCaptureState();
    }
    gCapturingKey.store(true, std::memory_order_release);
#ifdef TEST
    logger().debug(
        "[input] t={} capture begin: the panel's key row asked for a combination; every key and mouse button is "
        "consumed until all of them are released",
        GetTickCount64()
    );
#endif
}

void Overlay::cancelKeyCapture() {
#ifdef TEST
    bool const wasCapturing = gCapturingKey.load(std::memory_order_acquire);
#endif
    {
        std::lock_guard lock(gCaptureMutex);
        clearCaptureState();
        gCapturedKeys.reset();
    }
    gCapturingKey.store(false, std::memory_order_release);
#ifdef TEST
    if (wasCapturing) {
        logger().debug(
            "[input] t={} capture cancel: nothing committed (panel closing, focus lost or uninstall)",
            GetTickCount64()
        );
    }
#endif
}

bool Overlay::isCapturingKey() const { return gCapturingKey.load(std::memory_order_acquire); }

std::vector<int> Overlay::capturePreview() const {
    if (!gCapturingKey.load(std::memory_order_acquire)) return {};

    std::lock_guard lock(gCaptureMutex);
    return gCaptureCandidate;
}

std::optional<input::KeyBind> Overlay::takeCapturedKeys() {
    std::optional<input::KeyBind> result;
    {
        std::lock_guard lock(gCaptureMutex);
        result = std::move(gCapturedKeys);
        gCapturedKeys.reset();
    }
#ifdef TEST
    // Only an engaged result is worth a line: the panel polls this every frame while
    // it waits for the capture to finish.
    if (result) {
        logger().debug(
            "[input] t={} capture result taken by the panel: {}",
            GetTickCount64(),
            result->empty() ? std::string{"unbind"} : fmt::format("combo=\"{}\"", result->display())
        );
    }
#endif
    return result;
}

FrameStats Overlay::frameStats() const {
    FrameStats stats;
    stats.fps     = gFps.load(std::memory_order_relaxed);
    stats.frameMs = gFrameMs.load(std::memory_order_relaxed);
    stats.frames  = gFrameCount.load(std::memory_order_relaxed);
    return stats;
}

std::vector<float> Overlay::recentFrameMs() const {
    std::lock_guard lock(gFrameHistoryMutex);
    return gFrameHistory;
}

} // namespace neurodragon::ui
