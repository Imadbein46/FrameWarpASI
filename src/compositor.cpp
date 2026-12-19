#include "compositor.h"
#include "mouse.h"
#include <d3dcompiler.h>
#include <imgui.h>
#include <imgui_impl_dx12.h>
#include <climits>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <bcrypt.h>
#include <dxgi1_4.h>

static const char* kBlit = R"(
Texture2D<float4> src : register(t0);
float4 vs(uint i : SV_VertexID) : SV_Position { return float4((i << 1 & 2) * 2.0 - 1.0, 1.0 - (i & 2) * 2.0, 0, 1); }
float4 ps(float4 p : SV_Position) : SV_Target { return src.Load(int3(p.xy, 0)); }
)";

// What decides whether NVIDIA's runtime accepts the work: its exact build, and the driver. Logged once.
static std::string narrow(const wchar_t* text) {
    char out[256] = {};
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out, sizeof(out) - 1, nullptr, nullptr);
    return out;
}
static void logRuntime(const std::wstring& dir) {
    const std::wstring path = dir + L"\\nvngx_latewarp.dll";
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) { logLine("nvngx_latewarp.dll: cannot be read (error %lu)", GetLastError()); return; }
    LARGE_INTEGER size{};
    GetFileSizeEx(file, &size);
    char hex[65] = "?";
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 && BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0) {
        std::vector<UCHAR> buffer(1 << 16);
        DWORD got = 0;
        while (ReadFile(file, buffer.data(), DWORD(buffer.size()), &got, nullptr) && got) BCryptHashData(hash, buffer.data(), got, 0);
        UCHAR digest[32] = {};
        if (BCryptFinishHash(hash, digest, sizeof(digest), 0) == 0)
            for (int i = 0; i < 32; ++i) std::snprintf(hex + i * 2, 3, "%02X", digest[i]);
    }
    if (hash) BCryptDestroyHash(hash);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    CloseHandle(file);
    char version[64] = "unknown";
    DWORD ignored = 0;
    if (const DWORD n = GetFileVersionInfoSizeW(path.c_str(), &ignored)) {
        std::vector<char> data(n);
        VS_FIXEDFILEINFO* info = nullptr;
        UINT length = 0;
        if (GetFileVersionInfoW(path.c_str(), 0, n, data.data()) && VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &length) && info)
            std::snprintf(version, sizeof(version), "%u.%u.%u.%u", HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS),
                          HIWORD(info->dwFileVersionLS), LOWORD(info->dwFileVersionLS));
    }
    logLine("nvngx_latewarp.dll: version %s, %lld bytes, SHA-256 %s", version, size.QuadPart, hex);
    logLine("(the reference project was tested with 310.7.0, SHA-256 4CD075C1602458F731480DB39C8C84965FB15C36E77C5ECC3304A6C199A893D2)");
}

Compositor::~Compositor() {
    waitIdle();
    if (imguiFormat_ != DXGI_FORMAT_UNKNOWN) ImGui_ImplDX12_Shutdown();
    if (ImGui::GetCurrentContext()) ImGui::DestroyContext();
    latewarp_.releaseFeature();
    if (event_) CloseHandle(event_);
}

void Compositor::waitIdle() {
    if (!fence_ || fence_->GetCompletedValue() >= fenceValue_) return;
    fence_->SetEventOnCompletion(fenceValue_, event_);
    WaitForSingleObject(event_, 2000);
}

bool Compositor::init(ID3D12Device* device, ID3D12CommandQueue* queue, const std::wstring& dir) {
    device_ = device; queue_ = queue; dir_ = dir;
    event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    for (Slot& s : slots_)
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocator)))) return false;
    if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slots_[0].allocator.Get(), nullptr, IID_PPV_ARGS(&list_)))) return false;
    list_->Close();
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)))) return false;

    D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&srvHeap_)))) return false;
    heap = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    if (FAILED(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&rtvHeap_)))) return false;

    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER param{};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    param.DescriptorTable = {1, &range};
    param.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC desc{1, &param, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    Ptr<ID3DBlob> blob, error;
    if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)) ||
        FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root_))))
        return false;

    D3D12_QUERY_HEAP_DESC query{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kSlots, 0};
    D3D12_HEAP_PROPERTIES readback{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC buffer{D3D12_RESOURCE_DIMENSION_BUFFER, 0, kSlots * 8, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                               D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    if (FAILED(device->CreateQueryHeap(&query, IID_PPV_ARGS(&queries_))) ||
        FAILED(device->CreateCommittedResource(&readback, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&times_))))
        return false;

    // Frame Warp is NVIDIA's: only ask for it on an NVIDIA adapter.
    Ptr<IDXGIFactory4> factory;
    Ptr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC about{};
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) &&
        SUCCEEDED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) && SUCCEEDED(adapter->GetDesc(&about)))
        nvidia_ = about.VendorId == 0x10DE;
    if (adapter) {
        LARGE_INTEGER umd{};
        char text[64] = "unknown";
        if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd)))  // NVIDIA packs 621.47 as 32.0.16.2147
            std::snprintf(text, sizeof(text), "%d.%02d", (HIWORD(umd.LowPart) % 10) * 100 + LOWORD(umd.LowPart) / 100, LOWORD(umd.LowPart) % 100);
        logLine("GPU: %s, driver %s", narrow(about.Description).c_str(), text);
    }

    step("setup: overlay");
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    return true;
}

void Compositor::barrier(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES next) {
    if (from == next) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, next};
    list_->ResourceBarrier(1, &b);
}
void Compositor::to(Tex& t, D3D12_RESOURCE_STATES next) { barrier(t.res.Get(), t.state, next); t.state = next; }

D3D12_CPU_DESCRIPTOR_HANDLE Compositor::rtv(int i) const {
    D3D12_CPU_DESCRIPTOR_HANDLE h = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
    h.ptr += SIZE_T(i) * device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    return h;
}

bool Compositor::make(Tex& t, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags) {
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width_, height_, 1, 1, format, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, flags};
    t.state = D3D12_RESOURCE_STATE_COMMON;
    return SUCCEEDED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, t.state, nullptr, IID_PPV_ARGS(t.res.ReleaseAndGetAddressOf())));
}

bool Compositor::makePipeline(DXGI_FORMAT format, Ptr<ID3D12PipelineState>& out) {
    Ptr<ID3DBlob> vs, ps;
    if (FAILED(D3DCompile(kBlit, strlen(kBlit), nullptr, nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vs, nullptr)) ||
        FAILED(D3DCompile(kBlit, strlen(kBlit), nullptr, nullptr, nullptr, "ps", "ps_5_0", 0, 0, &ps, nullptr)))
        return false;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC p{};
    p.pRootSignature = root_.Get();
    p.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    p.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    p.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    p.SampleMask = UINT_MAX;
    p.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    p.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    p.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    p.NumRenderTargets = 1;
    p.RTVFormats[0] = format;
    p.SampleDesc.Count = 1;
    return SUCCEEDED(device_->CreateGraphicsPipelineState(&p, IID_PPV_ARGS(out.ReleaseAndGetAddressOf())));
}

// (Re)makes everything that depends on the frame's size and format.
bool Compositor::prepare(const D3D12_RESOURCE_DESC& d) {
    if (d.Width == width_ && d.Height == height_ && d.Format == format_) return true;
    DXGI_FORMAT warpFormat = d.Format;
    if (d.Format == DXGI_FORMAT_B8G8R8A8_UNORM) warpFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    else if (d.Format != DXGI_FORMAT_R8G8B8A8_UNORM && d.Format != DXGI_FORMAT_R10G10B10A2_UNORM && d.Format != DXGI_FORMAT_R16G16B16A16_FLOAT)
        return false;
    if (d.SampleDesc.Count != 1) return false;
    waitIdle();
    latewarp_.releaseFeature();
    width_ = static_cast<UINT>(d.Width); height_ = d.Height; format_ = d.Format;
    direct_ = warpFormat == d.Format;
    filled_ = false;
    const bool ok = make(stage_, d.Format, D3D12_RESOURCE_FLAG_NONE) && make(colour_, warpFormat, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) &&
                    make(output_, warpFormat, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) && make(depth_, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE) &&
                    make(mask_, DXGI_FORMAT_R8_UNORM, D3D12_RESOURCE_FLAG_NONE) && makePipeline(warpFormat, toColour_) && makePipeline(d.Format, toTarget_);
    if (!ok) { width_ = 0; return false; }
    D3D12_CPU_DESCRIPTOR_HANDLE h = srvHeap_->GetCPUDescriptorHandleForHeapStart();
    const UINT step = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    h.ptr += step;
    device_->CreateShaderResourceView(stage_.res.Get(), nullptr, h);
    h.ptr += step;
    device_->CreateShaderResourceView(output_.res.Get(), nullptr, h);
    device_->CreateRenderTargetView(colour_.res.Get(), nullptr, rtv(1));
    return true;
}

// The flat depth (mask == null) or the no-warp mask, written once through an upload buffer.
void Compositor::upload(Tex& t, Ptr<ID3D12Resource>& staging, const MaskSpec& spec, bool asDepth) {
    const core::Region region{spec.region[0], spec.region[1], spec.region[2], spec.region[3]};
    const D3D12_RESOURCE_DESC desc = t.res->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT foot{};
    UINT64 total = 0;
    device_->GetCopyableFootprints(&desc, 0, 1, 0, &foot, nullptr, nullptr, &total);
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC buffer{D3D12_RESOURCE_DIMENSION_BUFFER, 0, total, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                               D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                IID_PPV_ARGS(staging.ReleaseAndGetAddressOf())))) return;
    uint8_t* map = nullptr;
    if (FAILED(staging->Map(0, nullptr, reinterpret_cast<void**>(&map)))) return;
    for (UINT y = 0; y < height_; ++y) {
        uint8_t* row = map + y * foot.Footprint.RowPitch;
        for (UINT x = 0; x < width_; ++x) {
            const float u = (x + 0.5f) / width_, v = (y + 0.5f) / height_;
            if (asDepth) { reinterpret_cast<float*>(row)[x] = core::depthForPixel(u, v, spec.orbit, region); continue; }
            const float dx = x + 0.5f - width_ * 0.5f, dy = y + 0.5f - height_ * 0.5f, r = spec.crosshairRadius * height_;
            bool keep = dx * dx + dy * dy < r * r;
            for (int i = 0; i < spec.rects; ++i) {
                const float* q = spec.rect[i];
                keep = keep || (u >= q[0] && u < q[0] + q[2] && v >= q[1] && v < q[1] + q[3]);
            }
            row[x] = keep ? 255 : 0;
        }
    }
    staging->Unmap(0, nullptr);
    D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
    dst.pResource = t.res.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.pResource = staging.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint = foot;
    to(t, D3D12_RESOURCE_STATE_COPY_DEST);
    list_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    to(t, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

void Compositor::blit(Tex& source, int srvSlot, D3D12_CPU_DESCRIPTOR_HANDLE target, ID3D12PipelineState* pipeline) {
    to(source, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    ID3D12DescriptorHeap* heaps[] = {srvHeap_.Get()};
    list_->SetDescriptorHeaps(1, heaps);
    list_->SetGraphicsRootSignature(root_.Get());
    list_->SetPipelineState(pipeline);
    D3D12_GPU_DESCRIPTOR_HANDLE h = srvHeap_->GetGPUDescriptorHandleForHeapStart();
    h.ptr += UINT64(srvSlot) * device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    list_->SetGraphicsRootDescriptorTable(0, h);
    const D3D12_VIEWPORT view{0, 0, float(width_), float(height_), 0, 1};
    const D3D12_RECT all{0, 0, LONG(width_), LONG(height_)};
    list_->RSSetViewports(1, &view);
    list_->RSSetScissorRects(1, &all);
    list_->OMSetRenderTargets(1, &target, FALSE, nullptr);
    list_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list_->DrawInstanced(3, 1, 0, 0);
}

bool Compositor::warp(ID3D12Resource* target, const FrameJob& job) {
#ifndef FW_FAKE_NGX  // (FW_FAKE_NGX: a test build without NVIDIA's runtime. Never part of the real build.)
    if (!nvidia_) return false;
#endif
#ifndef FW_FAKE_NGX
    if (!latewarp_.tried()) {
        logLine("Frame Warp: starting NGX");
        logRuntime(dir_);
        latewarp_.init(device_.Get(), dir_, dir_ + L"\\FrameWarp-ngx-logs");
    }
    if (!latewarp_.ready()) return false;
#endif

    if (std::memcmp(&maskMade_, &job.mask, sizeof(MaskSpec)) != 0) { waitIdle(); maskMade_ = job.mask; filled_ = false; }
    const bool masked = job.mask.crosshairRadius > 0 || job.mask.rects > 0;
    if (!filled_) {
        upload(depth_, depthStaging_, job.mask, true);
        upload(mask_, maskStaging_, job.mask, false);
        filled_ = true;
    }

    Tex& copyInto = direct_ ? colour_ : stage_;
    barrier(target, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    to(copyInto, D3D12_RESOURCE_STATE_COPY_DEST);
    list_->CopyResource(copyInto.res.Get(), target);
    barrier(target, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    if (!direct_) {
        to(colour_, D3D12_RESOURCE_STATE_RENDER_TARGET);
        blit(stage_, 1, rtv(1), toColour_.Get());
    }
    to(colour_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    to(output_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    const core::Cameras c = core::makeCameras(job.yaw, job.pitch, job.horizontalFov, float(width_) / float(height_), job.mask.orbit);
    WarpInputs in;
    in.colour = colour_.res.Get();
    in.depth = depth_.res.Get();
    in.output = output_.res.Get();
    in.width = in.depthWidth = width_;
    in.height = in.depthHeight = height_;
    if (masked) { in.noWarpMask = mask_.res.Get(); in.maskWidth = width_; in.maskHeight = height_; }
    in.renderedWorldToView = c.renderedView;
    in.renderedViewToClip = c.projection;
    in.targetWorldToView = c.targetView;
    in.targetViewToClip = c.projection;
    step("Frame Warp: evaluate");
#ifdef FW_FAKE_NGX
    to(colour_, D3D12_RESOURCE_STATE_COPY_SOURCE);
    to(output_, D3D12_RESOURCE_STATE_COPY_DEST);
    list_->CopyResource(output_.res.Get(), colour_.res.Get());
    to(colour_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (frame_ == 5) {  // test only: dump the stand-in depth to a file once the GPU is done with it
        const D3D12_RESOURCE_DESC d = depth_.res->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT foot{};
        UINT64 total = 0;
        device_->GetCopyableFootprints(&d, 0, 1, 0, &foot, nullptr, nullptr, &total);
        D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC buf{D3D12_RESOURCE_DIMENSION_BUFFER, 0, total, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buf, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&depthDump_));
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = depthDump_.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = foot;
        src.pResource = depth_.res.Get(); src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        to(depth_, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        to(depth_, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        dumpPitch_ = foot.Footprint.RowPitch;
    }
    if (frame_ == 9 && depthDump_) {
        waitIdle();
        uint8_t* map = nullptr;
        if (SUCCEEDED(depthDump_->Map(0, nullptr, reinterpret_cast<void**>(&map)))) {
            FILE* f = _wfopen((dir_ + L"\\depth.bin").c_str(), L"wb");
            const uint32_t head[3] = {width_, height_, dumpPitch_};
            std::fwrite(head, 4, 3, f);
            std::fwrite(map, 1, size_t(dumpPitch_) * height_, f);
            std::fclose(f);
            depthDump_->Unmap(0, nullptr);
        }
    }
#else
    if (!latewarp_.evaluate(list_.Get(), in)) {  // the target is untouched
        if (!warpFailed_) logLine("Frame Warp unavailable: %s. 0xBAD0000B means NGX could not initialise it here", latewarp_.status().c_str());
        warpFailed_ = true;
        return false;
    }
#endif

    if (direct_) {
        to(output_, D3D12_RESOURCE_STATE_COPY_SOURCE);
        barrier(target, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        list_->CopyResource(target, output_.res.Get());
        barrier(target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    } else {
        barrier(target, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
        device_->CreateRenderTargetView(target, nullptr, rtv(0));
        blit(output_, 2, rtv(0), toTarget_.Get());
        barrier(target, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
    }
    return true;
}

void Compositor::overlay(ID3D12Resource* target, const FrameJob& job) {
    if (!job.showStats && !job.showGraph && !job.message && !job.showRegion) return;
    if (imguiFormat_ != format_) {
        waitIdle();
        if (imguiFormat_ != DXGI_FORMAT_UNKNOWN) ImGui_ImplDX12_Shutdown();
        if (!ImGui_ImplDX12_Init(device_.Get(), kSlots, format_, srvHeap_.Get(), srvHeap_->GetCPUDescriptorHandleForHeapStart(),
                                 srvHeap_->GetGPUDescriptorHandleForHeapStart())) { logLine("overlay could not be started"); imguiFormat_ = DXGI_FORMAT_UNKNOWN; return; }
        imguiFormat_ = format_;
    }
    step("overlay: build");
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(float(width_), float(height_));
    const uint64_t now = nowUs();
    io.DeltaTime = lastOverlayUs_ && now > lastOverlayUs_ ? (now - lastOverlayUs_) / 1e6f : 1.0f / 60;
    lastOverlayUs_ = now;
    io.FontGlobalScale = height_ >= 1800 ? 2.0f : height_ >= 1300 ? 1.5f : 1.0f;

    ImGui_ImplDX12_NewFrame();
    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(10, 10));
    ImGui::SetNextWindowBgAlpha(0.65f);
    ImGui::Begin("fw", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs);
    if (job.message) ImGui::TextUnformatted(job.message);
    if (job.showStats && job.stats) {
        ImGui::Text("FPS %.0f   %.2f ms   1%% low %.0f", job.stats->fps(), job.stats->averageMs(), job.stats->onePercentLow());
        ImGui::Text("Camera latency (est.) %.1f ms", latencyMs_);
        const char* warpText = !job.warpOn ? "OFF" : !nvidia_ ? "no NVIDIA GPU" : latewarp_.tried() && !latewarp_.ready() ? latewarp_.status().c_str()
                               : job.warp ? "ON" : "ON (paused)";
        ImGui::Text("Reflex 2 Frame Warp: %s", warpText);
        ImGui::Text("Camera model: %s", job.mask.orbit > 0 ? "third person (orbit)" : "first person");
        ImGui::Text("Reflex low latency: %s", !job.reflexOn ? "OFF" : job.reflexAvailable ? "ON" : "unavailable");
        ImGui::Text("Mouse: %s   %.4f deg/count", job.mouseSource, job.degreesPerCount);
    }
    if (job.showGraph && job.stats) {
        char label[32];
        std::snprintf(label, sizeof(label), "%.2f ms", job.stats->averageMs());
        ImGui::PlotLines("##frametime", job.stats->values(), job.stats->count(), job.stats->offset(), label, 0.0f, 50.0f,
                         ImVec2(320 * io.FontGlobalScale, 80 * io.FontGlobalScale));
        ImGui::TextUnformatted("frame time, 0-50 ms");
    }
    ImGui::End();
    if (job.showRegion && job.mask.orbit > 0) {  // where the plugin believes the character is
        const float* r = job.mask.region;
        ImGui::GetBackgroundDrawList()->AddEllipse(ImVec2(r[0] * width_, r[1] * height_), ImVec2(r[2] * width_, r[3] * height_), IM_COL32(255, 60, 200, 255), 0.0f, 48, 2.0f);
    }
    ImGui::Render();
    step("overlay: record");

    barrier(target, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
    device_->CreateRenderTargetView(target, nullptr, rtv(0));
    const D3D12_CPU_DESCRIPTOR_HANDLE h = rtv(0);
    list_->OMSetRenderTargets(1, &h, FALSE, nullptr);
    ID3D12DescriptorHeap* heaps[] = {srvHeap_.Get()};
    list_->SetDescriptorHeaps(1, heaps);
    ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), list_.Get());
    barrier(target, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
}

// Sample-to-GPU-finished time of an earlier frame. Display scanout is not in it.
void Compositor::readLatency(int i) {
    if (!slots_[i].timed) return;
    UINT64 gpuFrequency = 0, gpuNow = 0, cpuNow = 0, *map = nullptr;
    LARGE_INTEGER qpc;
    QueryPerformanceFrequency(&qpc);
    if (FAILED(queue_->GetTimestampFrequency(&gpuFrequency)) || !gpuFrequency || FAILED(queue_->GetClockCalibration(&gpuNow, &cpuNow))) return;
    const D3D12_RANGE range{SIZE_T(i) * 8, SIZE_T(i + 1) * 8};
    if (FAILED(times_->Map(0, &range, reinterpret_cast<void**>(&map)))) return;
    const double end = cpuNow * 1e6 / qpc.QuadPart + (double(map[i]) - double(gpuNow)) * 1e6 / gpuFrequency;
    const D3D12_RANGE none{0, 0};
    times_->Unmap(0, &none);
    const float ms = float((end - double(slots_[i].sampleUs)) / 1000.0);
    if (ms > 0 && ms < 500) latencyMs_ = latencyMs_ > 0 ? latencyMs_ * 0.9f + ms * 0.1f : ms;
}

void Compositor::run(ID3D12Resource* target, const FrameJob& job) {
    if (stalls_ >= 3 || (!job.warp && !job.showStats && !job.showGraph && !job.message && !job.showRegion)) return;
    step("frame: preparing textures");
    const D3D12_RESOURCE_DESC desc = target->GetDesc();
    if (!prepare(desc)) {
        static bool said = false;
        if (!said) logLine("frame format %u with %u samples is not supported: nothing is drawn", unsigned(desc.Format), desc.SampleDesc.Count);
        said = true;
        return;
    }
    const int i = int(frame_++ % kSlots);
    Slot& slot = slots_[i];
    if (fence_->GetCompletedValue() < slot.done) {
        fence_->SetEventOnCompletion(slot.done, event_);
        if (WaitForSingleObject(event_, 1000) != WAIT_OBJECT_0) {
            // Never stall the game again and again: after three times, stop drawing.
            logLine("GPU did not finish our work in 1 s (%d of 3)", ++stalls_);
            return;
        }
    }
    readLatency(i);
    step("frame: recording");
    HRESULT hr = slot.allocator->Reset();
    if (SUCCEEDED(hr)) hr = list_->Reset(slot.allocator.Get(), nullptr);
    if (FAILED(hr)) { logLine("command list reset failed: 0x%08lX", static_cast<unsigned long>(hr)); ++stalls_; return; }
    if (job.warp) warp(target, job);
    overlay(target, job);
    list_->EndQuery(queries_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i);
    list_->ResolveQueryData(queries_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i, 1, times_.Get(), UINT64(i) * 8);
    hr = list_->Close();
    if (FAILED(hr)) {  // states are unknown now: remake the textures
        logLine("our command list was refused: 0x%08lX", static_cast<unsigned long>(hr));
        ++stalls_;
        width_ = 0;
        return;
    }
    step("frame: submitting");
    ID3D12CommandList* lists[] = {list_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    queue_->Signal(fence_.Get(), ++fenceValue_);
    slot.done = fenceValue_;
    slot.sampleUs = job.sampleUs;
    slot.timed = true;
    hr = device_->GetDeviceRemovedReason();
    if (FAILED(hr)) { logLine("the GPU device was lost: 0x%08lX", static_cast<unsigned long>(hr)); stalls_ = 3; }
}
