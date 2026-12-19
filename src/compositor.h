// The deep module: everything done to a finished frame, behind one call.
// Both graphics APIs arrive here as "a D3D12 texture in the COMMON state".
#pragma once
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <string>
#include "core.h"
#include "latewarp.h"

struct MaskSpec {
    float crosshairRadius = 0;  // fraction of the height
    int rects = 0;
    float rect[8][4] = {};      // x, y, w, h as fractions of the screen
    // Third-person model (all four-byte members: this is compared with memcmp).
    float orbit = 0;            // 0: first person; otherwise the camera swings round a point this far in front of it
    float region[4] = {0.55f, 0.62f, 0.09f, 0.28f};  // the character: centre x, y, radius x, y as fractions of the screen
};

struct FrameJob {
    bool warp = false;
    float yaw = 0, pitch = 0, horizontalFov = 90;
    uint64_t sampleUs = 0;      // when the mouse position the shown camera stands for was taken
    MaskSpec mask;
    bool showStats = false, showGraph = false, showRegion = false;
    const core::FrameStats* stats = nullptr;
    bool warpOn = false, reflexOn = false, reflexAvailable = false;
    const char* mouseSource = "";
    float degreesPerCount = 0;
    const char* message = nullptr;  // a short notice, or null
};

class Compositor {
public:
    ~Compositor();
    bool init(ID3D12Device* device, ID3D12CommandQueue* queue, const std::wstring& pluginDir);
    void run(ID3D12Resource* target, const FrameJob& job);
    void waitIdle();
private:
    template <class T> using Ptr = Microsoft::WRL::ComPtr<T>;
    struct Tex { Ptr<ID3D12Resource> res; D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON; };
    struct Slot { Ptr<ID3D12CommandAllocator> allocator; UINT64 done = 0, sampleUs = 0; bool timed = false; };
    static constexpr int kSlots = 3;

    bool make(Tex& t, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags);
    void to(Tex& t, D3D12_RESOURCE_STATES next);
    void barrier(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES next);
    bool prepare(const D3D12_RESOURCE_DESC& target);
    bool makePipeline(DXGI_FORMAT format, Ptr<ID3D12PipelineState>& out);
    void upload(Tex& t, Ptr<ID3D12Resource>& staging, const MaskSpec& spec, bool asDepth);
    void blit(Tex& source, int srvSlot, D3D12_CPU_DESCRIPTOR_HANDLE rtv, ID3D12PipelineState* pipeline);
    bool warp(ID3D12Resource* target, const FrameJob& job);
    void overlay(ID3D12Resource* target, const FrameJob& job);
    void readLatency(int slot);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv(int i) const;

    Ptr<ID3D12Device> device_;
    Ptr<ID3D12CommandQueue> queue_;
    Ptr<ID3D12GraphicsCommandList> list_;
    Ptr<ID3D12Fence> fence_;
    Ptr<ID3D12DescriptorHeap> srvHeap_, rtvHeap_;
    Ptr<ID3D12RootSignature> root_;
    Ptr<ID3D12PipelineState> toColour_, toTarget_;
    Ptr<ID3D12QueryHeap> queries_;
    Ptr<ID3D12Resource> times_, depthStaging_, maskStaging_;
    HANDLE event_ = nullptr;
    Slot slots_[kSlots];
    UINT64 fenceValue_ = 0, frame_ = 0;
    Tex stage_, colour_, output_, depth_, mask_;
    UINT width_ = 0, height_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN, imguiFormat_ = DXGI_FORMAT_UNKNOWN;
    bool direct_ = false, filled_ = false, nvidia_ = false;
    MaskSpec maskMade_;
    Latewarp latewarp_;
    std::wstring dir_;
    float latencyMs_ = 0;
    int stalls_ = 0;
    bool warpFailed_ = false;
    Ptr<ID3D12Resource> depthDump_;  // FW_FAKE_NGX test builds only
    UINT dumpPitch_ = 0;
    uint64_t lastOverlayUs_ = 0;
};
