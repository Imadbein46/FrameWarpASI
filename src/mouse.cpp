// The takeover follows chasmlol/reflex2-framewarp-reshade (MIT, see THIRD_PARTY file).
#include "mouse.h"
#include <MinHook.h>
#include <atomic>
#include <mutex>

namespace mouse {
namespace {
std::mutex g_lock;
core::MouseHistory g_history;
std::atomic<HWND> g_ours{nullptr}, g_target{nullptr}, g_game{nullptr};
std::atomic<bool> g_takeover{false}, g_lowLevel{false}, g_refused{false};
std::atomic<DWORD> g_flags{0};

struct Kept { RAWINPUTHEADER header; RAWMOUSE mouse; };
constexpr uint64_t kKept = 4096;
constexpr uintptr_t kMadeUp = 0x4657000000000000ull, kMask = 0xFFFF000000000000ull;
Kept g_kept[kKept];
std::atomic<uint64_t> g_keptCount{0};

decltype(&RegisterRawInputDevices) o_register = nullptr;
decltype(&GetRawInputData) o_getData = nullptr;
decltype(&GetRawInputBuffer) o_getBuffer = nullptr;

void record(long dx, long dy) {
    std::lock_guard<std::mutex> hold(g_lock);
    g_history.add(nowUs(), dx, dy);
}

LRESULT CALLBACK lowLevelProc(int code, WPARAM w, LPARAM l) {
    if (code == HC_ACTION && w == WM_MOUSEMOVE && !g_takeover) {
        const auto* m = reinterpret_cast<const MSLLHOOKSTRUCT*>(l);
        POINT at;  // the cursor has not moved yet: the difference is this report's movement
        if (!(m->flags & LLMHF_INJECTED) && GetCursorPos(&at)) record(m->pt.x - at.x, m->pt.y - at.y);
    }
    return CallNextHookEx(nullptr, code, w, l);
}

constexpr UINT WM_USE_LOWLEVEL = WM_APP + 1;

LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM w, LPARAM l) {
    if (message == WM_USE_LOWLEVEL) {
        static HHOOK hook = nullptr;
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&windowProc), &self);
        if (!hook) hook = SetWindowsHookExW(WH_MOUSE_LL, lowLevelProc, self, 0);
        g_lowLevel = hook != nullptr;
        logLine("mouse: low-level hook %s", hook ? "installed" : "FAILED");
        return 0;
    }
    if (message == WM_INPUT_DEVICE_CHANGE) {
        if (HWND to = g_target.load() ? g_target.load() : g_game.load()) PostMessageW(to, message, w, l);
        return 0;
    }
    if (message == WM_INPUT && g_takeover) {
        RAWINPUT raw;
        UINT size = sizeof(raw);
        if (o_getData(reinterpret_cast<HRAWINPUT>(l), RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) != UINT(-1) &&
            raw.header.dwType == RIM_TYPEMOUSE) {
            DWORD process = 0;
            GetWindowThreadProcessId(GetForegroundWindow(), &process);
            const bool front = process == GetCurrentProcessId();
            HWND to = g_target.load() ? g_target.load() : g_game.load();
            if (to && (front || (g_flags & RIDEV_INPUTSINK))) {
                const uint64_t n = ++g_keptCount;
                g_kept[n % kKept] = {raw.header, raw.data.mouse};
                if (!(raw.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) record(raw.data.mouse.lLastX, raw.data.mouse.lLastY);
                PostMessageW(to, WM_INPUT, front ? RIM_INPUT : RIM_INPUTSINK, static_cast<LPARAM>(kMadeUp | n));
            }
        }
    }
    return DefWindowProcW(window, message, w, l);
}

DWORD WINAPI threadMain(void*) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    // Per-monitor DPI awareness, so hook points and cursor points are in the same units.
    using SetAwareness = HANDLE(WINAPI*)(HANDLE);
    if (auto set = reinterpret_cast<SetAwareness>(reinterpret_cast<void*>(
            GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetThreadDpiAwarenessContext"))))
        set(reinterpret_cast<HANDLE>(-4));
    WNDCLASSW cls{};
    cls.lpfnWndProc = windowProc;
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.lpszClassName = L"FrameWarpAsiMouse";
    RegisterClassW(&cls);
    g_ours = CreateWindowExW(0, cls.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, cls.hInstance, nullptr);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
    return 0;
}

bool isMouse(const RAWINPUTDEVICE& d) { return d.usUsagePage == 1 && d.usUsage == 2; }

// Point the game's mouse registration at our window. False if it is of a kind better left alone.
bool redirect(RAWINPUTDEVICE& d) {
    const DWORD kind = d.dwFlags & RIDEV_EXMODEMASK;
    if (g_refused || !g_ours || !isMouse(d) || (d.dwFlags & RIDEV_REMOVE) || kind == RIDEV_EXCLUDE || kind == RIDEV_PAGEONLY ||
        (d.dwFlags & RIDEV_CAPTUREMOUSE) == RIDEV_CAPTUREMOUSE)
        return false;
    g_flags = d.dwFlags;
    g_target = d.hwndTarget;
    d.dwFlags |= RIDEV_INPUTSINK;
    d.hwndTarget = g_ours;
    return true;
}

void useLowLevel() {
    if (!g_lowLevel.exchange(true)) PostMessageW(g_ours, WM_USE_LOWLEVEL, 0, 0);
}

BOOL WINAPI onRegister(PCRAWINPUTDEVICE devices, UINT count, UINT size) {
    if (!devices || size != sizeof(RAWINPUTDEVICE) || count == 0 || count > 32) return o_register(devices, count, size);
    RAWINPUTDEVICE mine[32];
    memcpy(mine, devices, count * size);
    bool taken = false, touched = false;
    for (UINT i = 0; i < count; ++i) {
        if (isMouse(mine[i])) touched = true;
        if (redirect(mine[i])) taken = true;
    }
    const BOOL ok = o_register(mine, count, size);
    if (ok && touched && g_ours) {
        g_takeover = taken;
        if (!taken) useLowLevel();
    }
    return ok;
}

UINT WINAPI onGetData(HRAWINPUT handle, UINT command, LPVOID data, PUINT size, UINT headerSize) {
    const uintptr_t value = reinterpret_cast<uintptr_t>(handle);
    if ((value & kMask) != kMadeUp) return o_getData(handle, command, data, size, headerSize);
    const uint64_t n = value & ~kMask;
    if (!size || headerSize != sizeof(RAWINPUTHEADER) || n > g_keptCount || n + kKept <= g_keptCount) return UINT(-1);
    RAWINPUT raw{};
    raw.header = g_kept[n % kKept].header;
    raw.data.mouse = g_kept[n % kKept].mouse;
    const UINT need = command == RID_HEADER ? sizeof(RAWINPUTHEADER) : sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE);
    if (!data) { *size = need; return 0; }
    if (*size < need) return UINT(-1);
    memcpy(data, &raw, need);
    return need;
}

// A game that reads raw input in buffers would not get the passed-on reports: hand its registration back.
bool giveBack() {
    g_refused = true;
    if (!g_takeover.exchange(false)) return false;
    RAWINPUTDEVICE d{1, 2, g_flags.load(), g_target.load()};
    o_register(&d, 1, sizeof(d));
    useLowLevel();
    return true;
}

UINT WINAPI onGetBuffer(PRAWINPUT data, PUINT size, UINT headerSize) {
    if (!g_refused && giveBack()) logLine("mouse: the game reads raw input in buffers, handing it back");
    return o_getBuffer(data, size, headerSize);
}

void begin() {
    CloseHandle(CreateThread(nullptr, 0, threadMain, nullptr, 0, nullptr));
    for (int i = 0; i < 200 && !g_ours; ++i) Sleep(1);
    if (!g_ours) return;
    UINT count = 0;
    GetRegisteredRawInputDevices(nullptr, &count, sizeof(RAWINPUTDEVICE));
    RAWINPUTDEVICE devices[32];
    if (count && count <= 32 && GetRegisteredRawInputDevices(devices, &count, sizeof(RAWINPUTDEVICE)) != UINT(-1))
        for (UINT i = 0; i < count; ++i)
            if (isMouse(devices[i])) {
                if (redirect(devices[i]) && o_register(&devices[i], 1, sizeof(RAWINPUTDEVICE))) { g_takeover = true; logLine("mouse: taking over the game's raw input"); }
                else useLowLevel();
                return;
            }
    useLowLevel();  // no raw mouse input yet; if the game registers later, onRegister sees it
}

void installHooks() {
    void* targets[3] = {};
    MH_CreateHookApiEx(L"user32", "RegisterRawInputDevices", reinterpret_cast<void*>(&onRegister), reinterpret_cast<void**>(&o_register), &targets[0]);
    MH_CreateHookApiEx(L"user32", "GetRawInputData", reinterpret_cast<void*>(&onGetData), reinterpret_cast<void**>(&o_getData), &targets[1]);
    MH_CreateHookApiEx(L"user32", "GetRawInputBuffer", reinterpret_cast<void*>(&onGetBuffer), reinterpret_cast<void**>(&o_getBuffer), &targets[2]);
    for (void* t : targets)
        if (!t || MH_EnableHook(t) != MH_OK) { g_refused = true; logLine("mouse: a raw input hook could not be set"); }
}
}  // namespace

void start(HWND gameWindow, bool takeover) {
    g_game = gameWindow;
    static std::once_flag once;
    std::call_once(once, [takeover] {
        if (takeover) installHooks();
        else g_refused = true;
        begin();
    });
}

core::MouseHistory::Sample latest() { std::lock_guard<std::mutex> hold(g_lock); return g_history.latest(); }
core::MouseHistory::Sample at(uint64_t us) { std::lock_guard<std::mutex> hold(g_lock); return g_history.at(us); }
bool handBack() { return giveBack(); }
const char* source() { return g_takeover ? "raw input" : g_lowLevel ? "low-level hook" : "none"; }
}  // namespace mouse
