// The ASI itself: hooks, the two API adapters (D3D12 native, D3D11 bridge), settings and hotkeys.
#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <MinHook.h>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cwchar>
#include <map>
#include <memory>
#include <mutex>
#include <vector>
#include "compositor.h"
#include "mouse.h"

using Microsoft::WRL::ComPtr;

static HMODULE g_module;
static std::wstring g_dir, g_ini;

uint64_t nowUs() {
    static LARGE_INTEGER f = [] { LARGE_INTEGER v; QueryPerformanceFrequency(&v); return v; }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return uint64_t(c.QuadPart / f.QuadPart) * 1000000 + uint64_t(c.QuadPart % f.QuadPart) * 1000000 / f.QuadPart;
}

static wchar_t g_logPath[MAX_PATH];
static SRWLOCK g_logLock = SRWLOCK_INIT;

static bool append(const char* text, DWORD length, DWORD creation) {
    HANDLE file = CreateFileW(g_logPath, FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, creation, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    WriteFile(file, text, length, &written, nullptr);
    CloseHandle(file);
    return true;
}
// Next to the plugin; in %TEMP% if that folder cannot be written.
static void openLog() {
    GetModuleFileNameW(g_module, g_logPath, MAX_PATH);
    wchar_t* slash = std::wcsrchr(g_logPath, L'\\');
    if (slash) slash[1] = 0;
    lstrcatW(g_logPath, L"FrameWarp.log");
    if (append("", 0, CREATE_ALWAYS)) return;
    GetTempPathW(MAX_PATH - 20, g_logPath);
    lstrcatW(g_logPath, L"FrameWarp.log");
    append("", 0, CREATE_ALWAYS);
}
static void writeLog(const char* fmt, va_list args) {
    char line[600];
    int n = std::vsnprintf(line, sizeof(line) - 2, fmt, args);
    n = n < 0 ? 0 : n > int(sizeof(line) - 3) ? int(sizeof(line) - 3) : n;
    line[n++] = '\r';
    line[n++] = '\n';
    AcquireSRWLockExclusive(&g_logLock);
    append(line, DWORD(n), OPEN_ALWAYS);
    ReleaseSRWLockExclusive(&g_logLock);
}
void logLine(const char* fmt, ...) { va_list a; va_start(a, fmt); writeLog(fmt, a); va_end(a); }
void logf(const char* fmt, ...) { va_list a; va_start(a, fmt); writeLog(fmt, a); va_end(a); }  // used by latewarp.cpp

static const char* g_step = "startup";
static bool g_trace = true;
void step(const char* what) {
    g_step = what;
    if (g_trace) logLine("  step: %s", what);
}
static void describe(const void* at, char* out, size_t size) {
    HMODULE owner = nullptr;
    char name[MAX_PATH] = "unknown";
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(at), &owner))
        GetModuleFileNameA(owner, name, MAX_PATH);
    const char* slash = std::strrchr(name, '\\');
    std::snprintf(out, size, "%s+0x%llX", slash ? slash + 1 : name,
                  static_cast<unsigned long long>(reinterpret_cast<const char*>(at) - reinterpret_cast<const char*>(owner)));
}
// Writes the first few faults in the process. Games may raise and handle some themselves; the last one before the
// log ends is the one that matters.
static LONG CALLBACK onFault(EXCEPTION_POINTERS* e) {
    static LONG said = 0;
    const DWORD code = e->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION) return EXCEPTION_CONTINUE_SEARCH;
    if (InterlockedIncrement(&said) <= 8) {
        char where[320];
        describe(e->ExceptionRecord->ExceptionAddress, where, sizeof(where));
        logLine("fault 0x%08lX in %s (our last step: %s)", code, where, g_step);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

// What else is in the process that also works on the picture.
static void logCompany() {
    for (const char* name : {"sl.interposer.dll", "sl.dlss_g.dll", "nvngx_dlssg.dll", "nvngx_latewarp.dll", "ReShade64.dll", "OptiScaler.dll",
                             "amd_fidelityfx_dx12.dll", "libxess.dll", "RTSSHooks64.dll", "gameoverlayrenderer64.dll"})
        if (GetModuleHandleA(name)) logLine("loaded: %s", name);
    for (const char* name : {"dxgi.dll", "d3d12.dll", "winmm.dll", "version.dll"}) {
        HMODULE m = GetModuleHandleA(name);
        char path[MAX_PATH], windows[MAX_PATH];
        if (m && GetModuleFileNameA(m, path, MAX_PATH) && GetWindowsDirectoryA(windows, MAX_PATH) && _strnicmp(path, windows, std::strlen(windows)))
            logLine("loaded from the game's side: %s", path);
    }
}

// ---------------------------------------------------------------- settings
struct Settings {
    bool enabled = true, rawInput = true, thirdPerson = false, showRegion = false;
    float region[4] = {0.55f, 0.62f, 0.09f, 0.28f};
    bool warp = true, reflex = false, stats = true, graph = true, invertY = false, warpWithCursor = false;
    float fov = 90, degreesPerCount = 0.022f, delayFrames = 1.0f;
    int keyStats = VK_F6, keyGraph = VK_F7, keyWarp = VK_F8, keyReflex = VK_F9, keyCalibrate = VK_F11;
    MaskSpec mask;
} g_cfg;

static float readFloat(const wchar_t* key, float fallback) {
    wchar_t text[64];
    GetPrivateProfileStringW(L"FrameWarp", key, L"", text, 64, g_ini.c_str());
    wchar_t* end = text;
    const float v = std::wcstof(text, &end);
    return end != text ? v : fallback;
}
static int readInt(const wchar_t* key, int fallback) { return int(GetPrivateProfileIntW(L"FrameWarp", key, fallback, g_ini.c_str())); }
static void save(const wchar_t* key, float value) {
    wchar_t text[32];
    std::swprintf(text, 32, L"%.6g", value);
    WritePrivateProfileStringW(L"FrameWarp", key, text, g_ini.c_str());
}

static void loadSettings() {
    Settings& c = g_cfg;
    c.enabled = readInt(L"Enabled", c.enabled);
    c.rawInput = readInt(L"RawInput", c.rawInput);
    c.thirdPerson = readInt(L"ThirdPerson", c.thirdPerson);
    c.showRegion = readInt(L"ShowCharacterRegion", c.showRegion);
    {
        wchar_t text[96];
        GetPrivateProfileStringW(L"FrameWarp", L"Character", L"", text, 96, g_ini.c_str());
        float r[4];
        if (std::swscanf(text, L"%f,%f,%f,%f", &r[0], &r[1], &r[2], &r[3]) == 4 && r[2] > 0.01f && r[3] > 0.01f)
            for (int i = 0; i < 4; ++i) c.region[i] = std::clamp(r[i], 0.0f, 1.0f);
    }
    c.warp = readInt(L"FrameWarp", c.warp);
    c.reflex = readInt(L"ReflexLowLatency", c.reflex);
    c.stats = readInt(L"ShowFpsLatency", c.stats);
    c.graph = readInt(L"ShowFrameGraph", c.graph);
    c.invertY = readInt(L"InvertY", c.invertY);
    c.warpWithCursor = readInt(L"WarpWithCursor", c.warpWithCursor);
    c.fov = std::clamp(readFloat(L"HorizontalFov", c.fov), 30.0f, 160.0f);
    c.degreesPerCount = std::clamp(readFloat(L"DegreesPerCount", c.degreesPerCount), 0.0001f, 1.0f);
    c.delayFrames = std::clamp(readFloat(L"DelayFrames", c.delayFrames), 0.0f, 4.0f);
    c.keyStats = readInt(L"KeyFpsLatency", c.keyStats);
    c.keyGraph = readInt(L"KeyFrameGraph", c.keyGraph);
    c.keyWarp = readInt(L"KeyFrameWarp", c.keyWarp);
    c.keyReflex = readInt(L"KeyReflex", c.keyReflex);
    c.keyCalibrate = readInt(L"KeyCalibrate", c.keyCalibrate);
    c.mask.crosshairRadius = std::clamp(readFloat(L"CrosshairRadius", 0), 0.0f, 0.5f);
    for (int i = 1; i <= 8; ++i) {
        wchar_t key[16], text[96];
        std::swprintf(key, 16, L"Keep%d", i);
        GetPrivateProfileStringW(L"FrameWarp", key, L"", text, 96, g_ini.c_str());
        float* q = c.mask.rect[c.mask.rects];
        if (std::swscanf(text, L"%f,%f,%f,%f", &q[0], &q[1], &q[2], &q[3]) == 4) ++c.mask.rects;
    }
}

// ---------------------------------------------------------------- Reflex low latency (NVAPI)
namespace reflex {
struct SleepMode { uint32_t version; uint8_t lowLatency, boost; uint32_t minimumIntervalUs; uint8_t useMarkers, useMinQueueTime, reserved[30]; };
static_assert(sizeof(SleepMode) == 44, "NV_SET_SLEEP_MODE_PARAMS_V1");
using Query = void*(__cdecl*)(uint32_t);
using SetMode = int(__cdecl*)(IUnknown*, SleepMode*);
using SleepFn = int(__cdecl*)(IUnknown*);
static SetMode setMode;
static SleepFn sleepNow;
static auto& applied = *new ComPtr<IUnknown>;  // the device low latency is on for; null when we have not turned it on
static bool available = true;

static bool load() {
    static const bool ok = [] {
        HMODULE dll = LoadLibraryW(L"nvapi64.dll");
        if (!dll) return false;
        auto query = reinterpret_cast<Query>(reinterpret_cast<void*>(GetProcAddress(dll, "nvapi_QueryInterface")));
        if (!query) return false;
        auto init = reinterpret_cast<int(__cdecl*)()>(query(0x0150e828));
        setMode = reinterpret_cast<SetMode>(query(0xac1ca9e0));
        sleepNow = reinterpret_cast<SleepFn>(query(0x852cd1d2));
        return init && setMode && sleepNow && init() == 0;
    }();
    return ok;
}

// Call once after each Present. Never touches the game's own Reflex unless the person turned ours on.
static void afterPresent(bool wanted, IUnknown* device) {
    if (!wanted && !applied) { available = true; return; }
    if (!load()) { available = false; return; }
    IUnknown* target = wanted ? device : nullptr;
    if (target != applied.Get()) {
        SleepMode mode{};
        mode.version = sizeof(mode) | (1u << 16);
        mode.lowLatency = wanted;
        const int status = setMode(wanted ? device : applied.Get(), &mode);
        available = status == 0;
        logLine("Reflex low latency %s: NVAPI status %d", wanted ? "on" : "off", status);
        applied = available ? target : nullptr;
    }
    if (applied) sleepNow(applied.Get());
}
}  // namespace reflex

// ---------------------------------------------------------------- adapters
static std::recursive_mutex g_lock;
static volatile LONG g_presents, g_queueCount, g_drawing, g_calls, g_inPresent;
// The D3D holders below are never destroyed: releasing graphics objects during process exit can hang or crash.
static auto& g_queues = *new std::map<IDXGISwapChain*, ComPtr<ID3D12CommandQueue>>;  // filled by the factory hooks
static auto& g_seen = *new std::vector<ComPtr<ID3D12CommandQueue>>;                   // direct queues seen at work
static thread_local bool t_inside = false;

struct Renderer {
    IDXGISwapChain* chain = nullptr;
    ComPtr<IUnknown> gameDevice, identity;  // identity: to notice a new device at an old address
    std::unique_ptr<Compositor> compositor;
    // D3D11 only: the bridge to D3D12.
    ComPtr<ID3D11Device5> device11;
    ComPtr<ID3D11DeviceContext4> context11;
    ComPtr<ID3D12Device> device12;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Resource> shared;
    ComPtr<ID3D11Texture2D> shared11;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D11Fence> fence11;
    UINT64 value = 0;

    bool initBridge(ID3D11Device* device) {
        ComPtr<ID3D11DeviceContext> context;
        device->GetImmediateContext(&context);
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device11))) || FAILED(context.As(&context11)) ||
            FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) || FAILED(dxgi->GetAdapter(&adapter)) ||
            FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device12)))) return false;
        D3D12_COMMAND_QUEUE_DESC q{};
        HANDLE handle = nullptr;
        if (FAILED(device12->CreateCommandQueue(&q, IID_PPV_ARGS(&queue))) ||
            FAILED(device12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence))) ||
            FAILED(device12->CreateSharedHandle(fence.Get(), nullptr, GENERIC_ALL, nullptr, &handle))) return false;
        const HRESULT hr = device11->OpenSharedFence(handle, IID_PPV_ARGS(&fence11));
        CloseHandle(handle);
        return SUCCEEDED(hr);
    }

    bool makeShared(const D3D11_TEXTURE2D_DESC& back) {
        DXGI_FORMAT format = back.Format;
        if (format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) format = DXGI_FORMAT_R8G8B8A8_UNORM;
        if (format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) format = DXGI_FORMAT_B8G8R8A8_UNORM;
        if (shared) {
            const D3D12_RESOURCE_DESC d = shared->GetDesc();
            if (d.Width == back.Width && d.Height == back.Height && d.Format == format) return true;
        }
        compositor->waitIdle();
        shared11.Reset(); shared.Reset();
        D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, back.Width, back.Height, 1, 1, format, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                              D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS};
        HANDLE handle = nullptr;
        if (FAILED(device12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&shared))) ||
            FAILED(device12->CreateSharedHandle(shared.Get(), nullptr, GENERIC_ALL, nullptr, &handle))) { shared.Reset(); return false; }
        const HRESULT hr = device11->OpenSharedResource1(handle, IID_PPV_ARGS(&shared11));
        CloseHandle(handle);
        if (FAILED(hr)) shared.Reset();
        return SUCCEEDED(hr);
    }

    void frame(const FrameJob& job) {
        ComPtr<IDXGISwapChain3> chain3;
        UINT index = 0;
        if (!job.warp && !job.showStats && !job.showGraph && !job.message) return;
        if (device11) {
            ComPtr<ID3D11Texture2D> back;
            if (FAILED(chain->GetBuffer(0, IID_PPV_ARGS(&back)))) return;
            D3D11_TEXTURE2D_DESC d;
            back->GetDesc(&d);
            if (d.SampleDesc.Count != 1 || !makeShared(d)) {
                static bool said = false;
                if (!said) logLine("D3D11 frame cannot be shared (format %u, %u samples): nothing is drawn", unsigned(d.Format), d.SampleDesc.Count);
                said = true;
                return;
            }
            context11->CopyResource(shared11.Get(), back.Get());
            context11->Signal(fence11.Get(), ++value);
            context11->Flush();
            queue->Wait(fence.Get(), value);
            compositor->run(shared.Get(), job);
            queue->Signal(fence.Get(), ++value);
            context11->Wait(fence11.Get(), value);
            context11->CopyResource(back.Get(), shared11.Get());
        } else {
            if (SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(&chain3)))) index = chain3->GetCurrentBackBufferIndex();
            ComPtr<ID3D12Resource> back;
            if (SUCCEEDED(chain->GetBuffer(index, IID_PPV_ARGS(&back)))) compositor->run(back.Get(), job);
        }
    }
};
static auto& g_renderer = *new std::unique_ptr<Renderer>;

static void hookQueueFallback(ID3D12Device* device);

// A D3D12 swap chain keeps a pointer to its queue. Look for one of the queues seen at work inside the object.
static ID3D12CommandQueue* queueInside(IDXGISwapChain* chain) {
    for (size_t offset = 0; offset < 4096; offset += sizeof(void*)) {
        void* value = nullptr;
        SIZE_T got = 0;
        if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<char*>(chain) + offset, &value, sizeof(value), &got)) break;
        for (auto& q : g_seen)
            if (value == q.Get()) return q.Get();
    }
    return nullptr;
}
static bool g_failed;  // the last makeRenderer failed for a reason that will not mend by next frame

static std::unique_ptr<Renderer> makeRenderer(IDXGISwapChain* chain) {
    step("setup: asking the swap chain for its device");
    auto r = std::make_unique<Renderer>();
    r->chain = chain;
    if (FAILED(chain->GetDevice(IID_PPV_ARGS(&r->identity)))) return nullptr;
    ComPtr<ID3D11Device> d11;
    ComPtr<ID3D12Device> d12;
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    if (SUCCEEDED(chain->GetDevice(IID_PPV_ARGS(&d12)))) {
        auto found = g_queues.find(chain);
        if (found != g_queues.end()) queue = found->second.Get();
        else {  // the swap chain was made before our hooks: watch for the game's direct queue
            hookQueueFallback(d12.Get());
            queue = queueInside(chain);
            if (queue) logLine("command queue: found inside the swap chain");
        }
        if (!queue) {
            static int tries = 0;
            if (++tries == 1 || tries == 60 || tries == 300)
                logLine("waiting for the command queue of swap chain %p (try %d, %u queues seen)", chain, tries, unsigned(g_seen.size()));
            return nullptr;
        }
        r->queue = queue;
        r->gameDevice = d12;
        device = d12.Get();
    } else if (SUCCEEDED(chain->GetDevice(IID_PPV_ARGS(&d11)))) {
        if (!r->initBridge(d11.Get())) { logLine("D3D11 bridge could not be made (needs Windows 10 1703 or newer)"); g_failed = true; return nullptr; }
        r->gameDevice = d11;
        device = r->device12.Get();
        queue = r->queue.Get();
    } else return nullptr;
    step("setup: making the drawing objects");
    r->compositor = std::make_unique<Compositor>();
    if (!r->compositor->init(device, queue, g_dir)) { logLine("compositor could not be made"); g_failed = true; return nullptr; }
    logLine("running on %s", d11 ? "D3D11 (through the D3D12 bridge)" : "D3D12");
    return r;
}

// ---------------------------------------------------------------- per frame
static core::FrameStats g_stats;
static char g_message[160];
static uint64_t g_messageUntil;

static void notice(const char* fmt, ...) {
    va_list a;
    va_start(a, fmt);
    std::vsnprintf(g_message, sizeof(g_message), fmt, a);
    va_end(a);
    g_messageUntil = nowUs() + 3000000;
    logLine("%s", g_message);
}

static void hotkeys(bool front) {
    static bool was[256];
    static int64_t calibrateFrom;
    static bool calibrating = false;
    static uint64_t calibrateAt = 0;
    auto pressed = [&](int key) {
        key &= 255;
        const bool down = (GetAsyncKeyState(key) & 0x8000) != 0;
        const bool edge = down && !was[key];
        was[key] = down;
        return edge && front;
    };
    Settings& c = g_cfg;
    auto toggle = [](bool& value, const wchar_t* key, const char* name) {
        value = !value;
        save(key, value);
        notice("%s: %s", name, value ? "ON" : "OFF");
    };
    if (pressed(c.keyStats)) toggle(c.stats, L"ShowFpsLatency", "FPS and latency");
    if (pressed(c.keyGraph)) toggle(c.graph, L"ShowFrameGraph", "Frame graph");
    if (pressed(c.keyWarp)) {
        if (GetAsyncKeyState(VK_CONTROL) & 0x8000) toggle(c.thirdPerson, L"ThirdPerson", "Third-person camera model");
        else toggle(c.warp, L"FrameWarp", "Reflex 2 Frame Warp");
    }
    if (pressed(c.keyReflex)) toggle(c.reflex, L"ReflexLowLatency", "Reflex low latency");
    const bool up = pressed(VK_PRIOR), down = pressed(VK_NEXT);
    if ((up || down) && (GetAsyncKeyState(VK_CONTROL) & 0x8000)) {
        c.degreesPerCount *= up ? 1.02f : 1 / 1.02f;
        save(L"DegreesPerCount", c.degreesPerCount);
        notice("Sensitivity: %.5f deg/count", c.degreesPerCount);
    }
    if (pressed(c.keyCalibrate)) {
        if (!calibrating) {
            calibrateFrom = mouse::latest().x;
            calibrateAt = nowUs();
            calibrating = true;
            notice("Calibrating: turn exactly one full circle, then press the key again");
        } else if (nowUs() - calibrateAt < 2000000) {
            calibrating = false;  // a double press: nothing was turned, and nothing should be switched or saved
            notice("Too quick: press once, turn one full circle slowly, press again");
        } else {
            calibrating = false;
            const int64_t counts = mouse::latest().x - calibrateFrom;
            const float v = core::degreesPerCountFromFullTurn(counts);
            logLine("calibration: %lld counts, mouse source %s, result %.5f deg/count", static_cast<long long>(counts), mouse::source(), v);
            if (v <= 0) {
                if (mouse::handBack()) notice("No mouse movement seen. Switched mouse method: calibrate again");
                else notice("Calibration failed: too little mouse movement");
            } else if (!core::plausibleSensitivity(v)) {
                notice("%.3f deg/count is not believable (expected 0.005 to 0.15): kept %.5f", v, c.degreesPerCount);
            } else {
                c.degreesPerCount = v;
                save(L"DegreesPerCount", v);
                notice("Calibrated: %.5f deg/count", v);
            }
        }
    }
}

static void onFrame(IDXGISwapChain* chain) {
    DXGI_SWAP_CHAIN_DESC desc{};
    if (FAILED(chain->GetDesc(&desc)) || desc.BufferDesc.Width < 640 || desc.BufferDesc.Height < 360) return;

    static uint64_t last = 0;
    static float smoothedUs = 16667;
    const uint64_t now = nowUs();
    if (g_renderer && g_renderer->chain != chain && now - last < 2000000) return;  // another, lesser swap chain
    ComPtr<IUnknown> identity;
    chain->GetDevice(IID_PPV_ARGS(&identity));
    if (!g_renderer || g_renderer->chain != chain || g_renderer->identity != identity) {
        static IDXGISwapChain* failedChain = nullptr;
        static uint64_t failedAt = 0;
        if (chain == failedChain && now - failedAt < 10000000) return;
        g_renderer.reset();
        g_failed = false;
        static IDXGISwapChain* told = nullptr;  // once per swap chain: this is retried until the queue is seen
        if (chain != told) logLine("preparing a %ux%u swap chain %p", desc.BufferDesc.Width, desc.BufferDesc.Height, chain);
        g_trace = chain != told;
        told = chain;
        g_renderer = makeRenderer(chain);
        if (!g_renderer) {
            if (g_failed) { failedChain = chain; failedAt = now; }
            return;
        }
        last = 0;
    }
    if (last && now - last < 1000000) {
        g_stats.add((now - last) / 1000.0f);
        smoothedUs = smoothedUs * 0.9f + float(now - last) * 0.1f;
    }
    last = now;

    mouse::start(desc.OutputWindow, g_cfg.rawInput);
    DWORD process = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &process);
    const bool front = process == GetCurrentProcessId();
    hotkeys(front);

    const Settings& c = g_cfg;
    CURSORINFO cursor{sizeof(cursor)};
    const bool pointer = GetCursorInfo(&cursor) && (cursor.flags & CURSOR_SHOWING);

    // The frame was drawn from where the mouse pointed about delayFrames ago; aim it where it points now.
    const uint64_t drawnUs = now - uint64_t(smoothedUs * c.delayFrames);
    const auto drawn = mouse::at(drawnUs), aimed = mouse::latest();

    FrameJob job;
    job.warpOn = c.warp;
    job.warp = c.warp && front && (c.warpWithCursor || !pointer);
    job.yaw = core::countsToAngle(aimed.x - drawn.x, c.degreesPerCount);
    job.pitch = core::countsToAngle(aimed.y - drawn.y, c.degreesPerCount) * (c.invertY ? -1.0f : 1.0f);
    job.horizontalFov = c.fov;
    job.sampleUs = job.warp ? now : drawnUs;
    job.mask = c.mask;
    if (c.thirdPerson) {
        job.mask.orbit = 3.0f;  // the unit is arbitrary: only its ratio to the far distance in core.h counts
        for (int i = 0; i < 4; ++i) job.mask.region[i] = c.region[i];
    }
    job.showRegion = c.showRegion && c.thirdPerson;
    job.showStats = c.stats;
    job.showGraph = c.graph;
    job.stats = &g_stats;
    job.reflexOn = c.reflex;
    job.reflexAvailable = reflex::available;
    job.mouseSource = mouse::source();
    job.degreesPerCount = c.degreesPerCount;
    job.message = now < g_messageUntil ? g_message : nullptr;
    static unsigned long long frames = 0;
    ++frames;
    g_trace = frames <= 3;
    if (frames == 1) logCompany();
    if (g_trace) logLine("frame %llu: drawing (warp %d, overlay %d/%d, format %u, swap effect %u)", frames, job.warp, job.showStats,
                         job.showGraph, unsigned(desc.BufferDesc.Format), unsigned(desc.SwapEffect));
    step("drawing");
    g_drawing = 1;
    g_renderer->frame(job);
    step("back in the game");
    if (frames == 3 || frames == 100 || frames == 1000) logLine("frame %llu: still running", frames);
    g_trace = false;
}

// ---------------------------------------------------------------- hooks
using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using ResizeFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using Resize1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT*, IUnknown* const*);
using ExecuteFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
using CreateFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using CreateHwndFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                                 const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
static ExecuteFn o_execute;

// The lock is not held over the real Present: it can wait for the window's thread, which may be waiting for us.
template <class Call>
static HRESULT present(IDXGISwapChain* chain, UINT flags, Call original) {
    InterlockedIncrement(&g_calls);
    if (t_inside || (flags & DXGI_PRESENT_TEST)) return original();
    InterlockedIncrement(&g_presents);
    struct Inside { Inside() { t_inside = true; } ~Inside() { t_inside = false; } } inside;  // cleared even if Present throws
    {
        std::lock_guard<std::recursive_mutex> hold(g_lock);
        onFrame(chain);
    }
    InterlockedIncrement(&g_inPresent);
    const HRESULT hr = original();
    InterlockedDecrement(&g_inPresent);
    step("after the game's Present");
    ComPtr<IUnknown> device;
    {
        std::lock_guard<std::recursive_mutex> hold(g_lock);
        if (FAILED(hr)) { logLine("Present failed: 0x%08lX", static_cast<unsigned long>(hr)); g_renderer.reset(); }
        else if (g_renderer && g_renderer->chain == chain) device = g_renderer->gameDevice;
    }
    if (device) {
        step("Reflex sleep");
        reflex::afterPresent(g_cfg.reflex, device.Get());
    }
    step("present returned to the game");
    return hr;
}
// Our commands may use the back buffers: let them finish before the game resizes.
static void beforeResize(IDXGISwapChain* s) {
    std::lock_guard<std::recursive_mutex> hold(g_lock);
    if (g_renderer && g_renderer->chain == s) g_renderer->compositor->waitIdle();
}
static void* slotOf(IUnknown* object, int index) { return (*reinterpret_cast<void***>(object))[index]; }
template <class F> static void hook(void* target, F detour, F* original) {
    const MH_STATUS made = MH_CreateHook(target, reinterpret_cast<void*>(detour), reinterpret_cast<void**>(original));
    if (made == MH_ERROR_ALREADY_CREATED) return;
    if (made != MH_OK || MH_EnableHook(target) != MH_OK) logLine("a hook could not be set");
}

// The swap chain's functions are replaced in its function table, not by patching their code: RivaTuner and others
// patch the same code and can wipe out a second patch. One entry for each kind of table seen.
static volatile LONG g_chainSeen;
constexpr int kEntries = 4;
static const int kSlot[kEntries] = {8, 13, 22, 39};  // Present, ResizeBuffers, Present1, ResizeBuffers1
struct Table { void** vtable; void* original[kEntries]; };
static Table g_tables[8];
static volatile LONG g_tableCount;

template <class F> static F originalOf(void* object, int which) {
    void** vtable = *static_cast<void***>(object);
    for (LONG i = 0; i < g_tableCount; ++i)
        if (g_tables[i].vtable == vtable && g_tables[i].original[which]) return reinterpret_cast<F>(g_tables[i].original[which]);
    return reinterpret_cast<F>(g_tables[0].original[which]);  // a copy of a table we patched
}
static HRESULT STDMETHODCALLTYPE onPresent(IDXGISwapChain* s, UINT sync, UINT flags) {
    const auto original = originalOf<PresentFn>(s, 0);
    return present(s, flags, [&] { return original(s, sync, flags); });
}
static HRESULT STDMETHODCALLTYPE onResize(IDXGISwapChain* s, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT flags) {
    beforeResize(s);
    return originalOf<ResizeFn>(s, 1)(s, n, w, h, f, flags);
}
static HRESULT STDMETHODCALLTYPE onPresent1(IDXGISwapChain1* s, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* p) {
    const auto original = originalOf<Present1Fn>(s, 2);
    return present(s, flags, [&] { return original(s, sync, flags, p); });
}
static HRESULT STDMETHODCALLTYPE onResize1(IDXGISwapChain3* s, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT flags, const UINT* masks,
                                           IUnknown* const* queues) {
    beforeResize(s);
    return originalOf<Resize1Fn>(s, 3)(s, n, w, h, f, flags, masks, queues);
}

// Caller holds hookChain's lock.
static void patch(IUnknown* object, int which, void* detour) {
    void** vtable = *reinterpret_cast<void***>(object);
    void** slot = &vtable[kSlot[which]];
    if (*slot == detour) return;
    Table* table = nullptr;
    for (LONG i = 0; i < g_tableCount; ++i)
        if (g_tables[i].vtable == vtable) table = &g_tables[i];
    if (!table) {
        if (g_tableCount >= 8) return;
        table = &g_tables[g_tableCount];
        table->vtable = vtable;
        InterlockedIncrement(&g_tableCount);
        if (which == 0) logLine("game swap chain: hooked");
    }
    if (table->original[which]) return;  // someone else has since replaced our entry and calls it: leave it
    MEMORY_BASIC_INFORMATION about{};
    VirtualQuery(slot, &about, sizeof(about));
    const bool runs = (about.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof(void*), runs ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE, &old)) {
        logLine("a swap chain entry could not be changed: error %lu", GetLastError());
        return;
    }
    table->original[which] = *slot;
    InterlockedExchangePointer(slot, detour);
    VirtualProtect(slot, sizeof(void*), old, &old);
}
static void hookChain(IDXGISwapChain* chain) {
    static SRWLOCK lock = SRWLOCK_INIT;  // called from the game's threads and from ours
    struct Held { Held() { AcquireSRWLockExclusive(&lock); } ~Held() { ReleaseSRWLockExclusive(&lock); } } held;
    InterlockedExchange(&g_chainSeen, 1);
    patch(chain, 0, reinterpret_cast<void*>(&onPresent));
    patch(chain, 1, reinterpret_cast<void*>(&onResize));
    ComPtr<IDXGISwapChain1> chain1;
    if (SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(&chain1)))) patch(chain1.Get(), 2, reinterpret_cast<void*>(&onPresent1));
    ComPtr<IDXGISwapChain3> chain3;
    if (SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(&chain3)))) patch(chain3.Get(), 3, reinterpret_cast<void*>(&onResize1));
}
static void STDMETHODCALLTYPE onExecute(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists) {
    if (!t_inside && q->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        ComPtr<ID3D12Device> device;
        std::unique_lock<std::recursive_mutex> hold(g_lock, std::try_to_lock);
        if (hold.owns_lock() && g_seen.size() < 32 &&
            std::none_of(g_seen.begin(), g_seen.end(), [q](const auto& have) { return have.Get() == q; })) {
            g_seen.emplace_back(q);
            InterlockedExchange(&g_queueCount, LONG(g_seen.size()));
        }
    }
    o_execute(q, n, lists);
}
static void remember(IUnknown* device, IDXGISwapChain* chain) {
    ComPtr<ID3D12CommandQueue> q;
    if (device && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&q)))) {
        std::lock_guard<std::recursive_mutex> hold(g_lock);
        g_queues[chain] = q;
        logLine("swap chain made: %p, its command queue is known", chain);
    }
    hookChain(chain);
}
template <int N> struct FactoryHooks {
    static inline CreateFn o_create;
    static inline CreateHwndFn o_createHwnd;
    static HRESULT STDMETHODCALLTYPE onCreate(IDXGIFactory* f, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* d, IDXGISwapChain** out) {
        const HRESULT hr = o_create(f, dev, d, out);
        if (SUCCEEDED(hr) && out && *out) remember(dev, *out);
        return hr;
    }
    static HRESULT STDMETHODCALLTYPE onCreateHwnd(IDXGIFactory2* f, IUnknown* dev, HWND w, const DXGI_SWAP_CHAIN_DESC1* d,
                                                  const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs, IDXGIOutput* o, IDXGISwapChain1** out) {
        const HRESULT hr = o_createHwnd(f, dev, w, d, fs, o, out);
        if (SUCCEEDED(hr) && out && *out) remember(dev, *out);
        return hr;
    }
    static void install(IUnknown* factory) {
        hook(slotOf(factory, 10), &onCreate, &o_create);
        ComPtr<IDXGIFactory2> two;
        if (SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(&two)))) hook(slotOf(two.Get(), 15), &onCreateHwnd, &o_createHwnd);
    }
};
static void hookFactory(void* made) {
    static void* known[2];
    static SRWLOCK lock = SRWLOCK_INIT;
    IUnknown* factory = static_cast<IUnknown*>(made);
    void* target = slotOf(factory, 10);
    AcquireSRWLockExclusive(&lock);
    if (target != known[0] && target != known[1]) {
        if (!known[0]) { known[0] = target; FactoryHooks<0>::install(factory); logLine("game made a DXGI factory: hooked"); }
        else if (!known[1]) { known[1] = target; FactoryHooks<1>::install(factory); }
    }
    ReleaseSRWLockExclusive(&lock);
}

using Factory1Fn = HRESULT(WINAPI*)(REFIID, void**);
using Factory2Fn = HRESULT(WINAPI*)(UINT, REFIID, void**);
static Factory1Fn o_factory, o_factory1;
static Factory2Fn o_factory2;
static HRESULT WINAPI onFactory(REFIID id, void** out) {
    const HRESULT hr = o_factory(id, out);
    if (SUCCEEDED(hr) && out && *out) hookFactory(*out);
    return hr;
}
static HRESULT WINAPI onFactory1(REFIID id, void** out) {
    const HRESULT hr = o_factory1(id, out);
    if (SUCCEEDED(hr) && out && *out) hookFactory(*out);
    return hr;
}
static HRESULT WINAPI onFactory2(UINT flags, REFIID id, void** out) {
    const HRESULT hr = o_factory2(flags, id, out);
    if (SUCCEEDED(hr) && out && *out) hookFactory(*out);
    return hr;
}
static decltype(&D3D11CreateDeviceAndSwapChain) o_deviceAndChain;
static HRESULT WINAPI onDeviceAndChain(IDXGIAdapter* a, D3D_DRIVER_TYPE type, HMODULE soft, UINT flags, const D3D_FEATURE_LEVEL* levels, UINT count,
                                       UINT sdk, const DXGI_SWAP_CHAIN_DESC* d, IDXGISwapChain** chain, ID3D11Device** dev,
                                       D3D_FEATURE_LEVEL* level, ID3D11DeviceContext** context) {
    const HRESULT hr = o_deviceAndChain(a, type, soft, flags, levels, count, sdk, d, chain, dev, level, context);
    if (SUCCEEDED(hr) && chain && *chain) hookChain(*chain);
    return hr;
}

static void hookQueueFallback(ID3D12Device* device) {
    static bool done = false;
    if (done) return;
    done = true;
    D3D12_COMMAND_QUEUE_DESC desc{};
    ComPtr<ID3D12CommandQueue> q;
    if (SUCCEEDED(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&q)))) hook(slotOf(q.Get(), 10), &onExecute, &o_execute);
}

// The system's own DLL, even when the ASI loader carries the same name.
static HMODULE systemDll(const wchar_t* name) {
    wchar_t path[MAX_PATH];
    const UINT n = GetSystemDirectoryW(path, MAX_PATH);
    if (!n || n > MAX_PATH - 32) return nullptr;
    lstrcatW(path, L"\\");
    lstrcatW(path, name);
    return LoadLibraryW(path);
}
template <class F> static void hookExport(HMODULE dll, const char* name, F detour, F* original) {
    void* target = dll ? reinterpret_cast<void*>(GetProcAddress(dll, name)) : nullptr;
    if (target) hook(target, detour, original);
    else logLine("%s was not found", name);
}

// Startup only watches for the game making its own graphics objects. Nothing is created here.
static void hookStartup() {
    const HMODULE dxgi = systemDll(L"dxgi.dll"), d3d11 = systemDll(L"d3d11.dll");
    hookExport(dxgi, "CreateDXGIFactory", &onFactory, &o_factory);
    hookExport(dxgi, "CreateDXGIFactory1", &onFactory1, &o_factory1);
    hookExport(dxgi, "CreateDXGIFactory2", &onFactory2, &o_factory2);
    hookExport(d3d11, "D3D11CreateDeviceAndSwapChain", &onDeviceAndChain, &o_deviceAndChain);
}

// For a game whose swap chain was made before we were loaded: once it has been running a while, and only if
// nothing has been seen, take the addresses from a swap chain of our own.
static BOOL CALLBACK isGameWindow(HWND w, LPARAM found) {
    DWORD process = 0;
    GetWindowThreadProcessId(w, &process);
    RECT r{};
    if (process == GetCurrentProcessId() && IsWindowVisible(w) && GetClientRect(w, &r) && r.right >= 640 && r.bottom >= 360)
        *reinterpret_cast<bool*>(found) = true;
    return TRUE;
}
static DWORD WINAPI watchdog(void*) {
    for (int i = 1; i <= 18; ++i) {
        Sleep(10000);
        logLine("status at %d s: %ld presents handled of %ld calls, %ld inside the game's Present now, %ld queues seen, %s, last step: %s",
                i * 10, g_presents, g_calls, g_inPresent, g_queueCount, g_drawing ? "drawing" : "not drawing", g_step);
        for (LONG t = 0; t < g_tableCount; ++t) {
            void* now = g_tables[t].vtable[8];
            if (now == reinterpret_cast<void*>(&onPresent)) continue;
            char where[320];
            describe(now, where, sizeof(where));
            logLine("  our Present entry was replaced by %s", where);
        }
    }
    return 0;
}

static DWORD WINAPI lateStart(void*) {
    for (int shown = 0; shown < 100 && !g_chainSeen;) {  // 10 seconds with a window on screen
        Sleep(100);
        bool window = false;
        EnumWindows(isGameWindow, reinterpret_cast<LPARAM>(&window));
        if (window) ++shown;
    }
    if (g_chainSeen) return 0;
    logLine("no swap chain seen being made: trying a temporary one");
    HWND window = CreateWindowExW(0, L"STATIC", L"", WS_OVERLAPPED, 0, 0, 8, 8, nullptr, nullptr, nullptr, nullptr);
    DXGI_SWAP_CHAIN_DESC d{};
    d.BufferCount = 1;
    d.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.OutputWindow = window;
    d.SampleDesc.Count = 1;
    d.Windowed = TRUE;
    ComPtr<IDXGISwapChain> chain;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    const HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d, &chain,
                                                     &device, nullptr, &context);
    if (SUCCEEDED(hr)) hookChain(chain.Get());
    else logLine("temporary swap chain failed: 0x%08lX", static_cast<unsigned long>(hr));
    chain.Reset();
    if (window) DestroyWindow(window);
    return 0;
}

extern "C" __declspec(dllexport) void InitializeASI() {
    static bool done = false;
    if (done) return;
    done = true;
    logLine("InitializeASI: start");
    HMODULE pinned;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&InitializeASI), &pinned);
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(g_module, path, MAX_PATH);
    g_dir = path;
    g_dir.resize(g_dir.find_last_of(L"\\/"));
    g_ini = g_dir + L"\\FrameWarp.ini";
    loadSettings();
    if (!g_cfg.enabled) { logLine("Enabled=0: doing nothing"); return; }
    AddVectoredExceptionHandler(1, onFault);
    if (MH_Initialize() != MH_OK) { logLine("MinHook did not start"); return; }
    hookStartup();
    CloseHandle(CreateThread(nullptr, 0, lateStart, nullptr, 0, nullptr));
    CloseHandle(CreateThread(nullptr, 0, watchdog, nullptr, 0, nullptr));
    logLine("InitializeASI: done, waiting for the game's swap chain");
}

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = module;
        DisableThreadLibraryCalls(module);
        openLog();
        logLine("FrameWarp 6 (" __DATE__ ") loaded");
    }
    return TRUE;
}
