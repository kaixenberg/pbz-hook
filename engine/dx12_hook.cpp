#include "dx12_hook.h"

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <vector>

#include "gamethread.h"
#include "imgui.h"
#include "imgui_impl_dx12.h"
#include "imgui_impl_win32.h"
#include "log.h"
#include "paths.h"
#include "ui.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace pbz {
namespace {

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using ResizeBuffersFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using ResizeBuffers1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT,
                                                     const UINT*, IUnknown* const*);
using ExecuteCommandListsFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
using SetColorSpace1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, DXGI_COLOR_SPACE_TYPE);
using SetHDRMetaDataFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain4*, DXGI_HDR_METADATA_TYPE, UINT, void*);

PresentFn oPresent = nullptr;
Present1Fn oPresent1 = nullptr;
ResizeBuffersFn oResizeBuffers = nullptr;
ResizeBuffers1Fn oResizeBuffers1 = nullptr;
ExecuteCommandListsFn oExecuteCommandLists = nullptr;
SetColorSpace1Fn oSetColorSpace1 = nullptr;
SetHDRMetaDataFn oSetHDRMetaData = nullptr;

// vtable slots (fixed by the COM interface definitions)
constexpr int kSlotPresent = 8;
constexpr int kSlotResizeBuffers = 13;
constexpr int kSlotPresent1 = 22;
constexpr int kSlotSetColorSpace1 = 38;
constexpr int kSlotResizeBuffers1 = 39;
constexpr int kSlotSetHDRMetaData = 40;
constexpr int kSlotExecuteCommandLists = 10;

constexpr float kDefaultPaperWhite = 203.0f;  // BT.2408 reference white, when Windows doesn't say

std::atomic<ID3D12CommandQueue*> g_capturedQueue{nullptr};
// Serializes drawing (presenter thread) against back-buffer release/recreation in ResizeBuffers,
// which frame-generation setups call from a different thread than Present.
std::timed_mutex g_renderMutex;
WNDPROC g_origWndProc = nullptr;
thread_local bool t_inPresent = false;
std::atomic<bool> g_resetInput{false};  // set when the menu opens/closes: drop stale ImGui input

// Serializes ImGui between the window thread (input) and the presenting thread (drawing).
// It refuses to be taken twice by the same thread instead of deadlocking: a Win32 call made
// while handling one message can synchronously deliver another message to the same window
// procedure (ReleaseCapture -> WM_CAPTURECHANGED froze the game when the menu was dragged).
std::mutex g_imguiMutex;
thread_local bool t_holdsImGui = false;

class ImGuiLock {
public:
    ImGuiLock() {
        if (t_holdsImGui) return;
        lock_ = std::unique_lock<std::mutex>(g_imguiMutex);
        t_holdsImGui = true;
    }
    ~ImGuiLock() {
        if (lock_.owns_lock()) t_holdsImGui = false;
    }
    ImGuiLock(const ImGuiLock&) = delete;
    ImGuiLock& operator=(const ImGuiLock&) = delete;
    explicit operator bool() const { return lock_.owns_lock(); }

private:
    std::unique_lock<std::mutex> lock_;
};

// Diagnostics: how often each hook fires (logged a few times after startup).
std::atomic<uint64_t> g_nPresent{0}, g_nPresent1{0}, g_nExecute{0}, g_nExecuteDirect{0};

// Which DIRECT queue each thread last submitted to. With frame generation (Streamline / FSR)
// the swap chain is presented from its own thread and queue; the overlay must be submitted on
// that queue, not on the game's main render queue.
thread_local ID3D12CommandQueue* t_lastDirectQueue = nullptr;
struct QueueSeen {
    DWORD tid;
    ID3D12CommandQueue* queue;
};
std::mutex g_queueSeenMutex;
QueueSeen g_queueSeen[32];
int g_queueSeenCount = 0;
ULONGLONG g_hooksInstalledAt = 0;

void NoteQueue(ID3D12CommandQueue* queue) {
    if (queue == t_lastDirectQueue) return;
    t_lastDirectQueue = queue;
    std::lock_guard<std::mutex> lock(g_queueSeenMutex);
    DWORD tid = GetCurrentThreadId();
    for (int i = 0; i < g_queueSeenCount; ++i)
        if (g_queueSeen[i].tid == tid && g_queueSeen[i].queue == queue) return;
    if (g_queueSeenCount < 32) g_queueSeen[g_queueSeenCount++] = {tid, queue};
}

void LogQueuesSeen() {
    std::lock_guard<std::mutex> lock(g_queueSeenMutex);
    for (int i = 0; i < g_queueSeenCount; ++i)
        Log("  direct queue %p used by thread %lu", static_cast<void*>(g_queueSeen[i].queue), g_queueSeen[i].tid);
}

// ------------------------------------------------------------------ HDR / colour space
//
// The overlay has to know how the back buffer encodes colour (SDR, HDR10 or scRGB). The game
// says so with IDXGISwapChain3::SetColorSpace1, but usually once at startup, before these hooks
// exist; later calls (HDR switched in the game's settings) are caught. Until then the screen's
// HDR state, the back buffer format and the game's own HDR setting decide.

const char* ColourSpaceName(int cs) {
    switch (cs) {
        case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709: return "sRGB (SDR)";
        case DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709: return "scRGB (HDR, linear)";
        case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020: return "HDR10 (ST.2084, BT.2020)";
        case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020: return "BT.2020 SDR";
        default: return "other";
    }
}

struct ChainColour {
    void* chain = nullptr;  // IUnknown identity of the swap chain
    int colourSpace = -1;   // last SetColorSpace1, -1 = not seen
    int hdrMetadata = -1;   // last SetHDRMetaData: 1 = HDR10 metadata, 0 = none, -1 = not seen
};
std::mutex g_colourMutex;
ChainColour g_chainColours[8];
int g_chainColourNext = 0;
std::atomic<int> g_gameHdrSetting{-1};

void* Identity(IUnknown* p) {
    IUnknown* u = nullptr;
    if (!p || FAILED(p->QueryInterface(IID_PPV_ARGS(&u))) || !u) return p;
    u->Release();  // the object stays alive: the caller holds it
    return u;
}

ChainColour& ColourRecord(void* chain) {  // g_colourMutex held
    for (ChainColour& r : g_chainColours)
        if (r.chain == chain) return r;
    for (ChainColour& r : g_chainColours) {
        if (!r.chain) {
            r.chain = chain;
            return r;
        }
    }
    ChainColour& r = g_chainColours[g_chainColourNext++ % 8];
    r = ChainColour{};
    r.chain = chain;
    return r;
}

ChainColour FindColourRecord(void* chain) {
    std::lock_guard<std::mutex> lock(g_colourMutex);
    for (const ChainColour& r : g_chainColours)
        if (r.chain == chain) return r;
    return ChainColour{};
}

HRESULT STDMETHODCALLTYPE HkSetColorSpace1(IDXGISwapChain3* sc, DXGI_COLOR_SPACE_TYPE cs) {
    HRESULT hr = oSetColorSpace1(sc, cs);
    if (SUCCEEDED(hr)) {
        void* id = Identity(sc);
        bool changed;
        {
            std::lock_guard<std::mutex> lock(g_colourMutex);
            ChainColour& r = ColourRecord(id);
            changed = r.colourSpace != static_cast<int>(cs);
            r.colourSpace = static_cast<int>(cs);
        }
        if (changed) Log("The game set its swap chain's colour space to %s", ColourSpaceName(cs));
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE HkSetHDRMetaData(IDXGISwapChain4* sc, DXGI_HDR_METADATA_TYPE type, UINT size, void* data) {
    HRESULT hr = oSetHDRMetaData(sc, type, size, data);
    if (SUCCEEDED(hr)) {
        void* id = Identity(sc);
        int value = type == DXGI_HDR_METADATA_TYPE_NONE ? 0 : 1;
        bool changed;
        {
            std::lock_guard<std::mutex> lock(g_colourMutex);
            ChainColour& r = ColourRecord(id);
            changed = r.hdrMetadata != value;
            r.hdrMetadata = value;
        }
        if (changed) Log("The game %s HDR metadata on its swap chain", value ? "set" : "cleared");
    }
    return hr;
}

// The screen the game window is on. Queried with a fresh DXGI factory (an old factory keeps
// reporting the HDR state from when it was created).
struct DisplayInfo {
    bool valid = false;
    bool screenHdr = false;  // Windows HDR is on for this screen
    float sdrWhite = 0;      // Windows "SDR content brightness" there, in nits
    float maxNits = 0;
    wchar_t device[32] = L"";
};

float WindowsSdrWhiteNits(const wchar_t* gdiName) {
    UINT32 pathCount = 0, modeCount = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS) return 0;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr) !=
        ERROR_SUCCESS)
        return 0;
    for (UINT32 i = 0; i < pathCount; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = paths[i].sourceInfo.adapterId;
        source.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS ||
            wcscmp(source.viewGdiDeviceName, gdiName) != 0)
            continue;
        DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
        white.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        white.header.size = sizeof(white);
        white.header.adapterId = paths[i].targetInfo.adapterId;
        white.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&white.header) == ERROR_SUCCESS)
            return static_cast<float>(white.SDRWhiteLevel) * 80.0f / 1000.0f;  // 1000 = 80 nits
    }
    return 0;
}

DisplayInfo QueryDisplay(HWND hwnd) {
    DisplayInfo info;
    HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return info;
    IDXGIAdapter1* adapter = nullptr;
    for (UINT a = 0; !info.valid && factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
        IDXGIOutput* output = nullptr;
        for (UINT o = 0; !info.valid && adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
            DXGI_OUTPUT_DESC desc{};
            if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == monitor) {
                info.valid = true;
                wcsncpy(info.device, desc.DeviceName, 31);
                IDXGIOutput6* output6 = nullptr;
                if (SUCCEEDED(output->QueryInterface(IID_PPV_ARGS(&output6)))) {
                    DXGI_OUTPUT_DESC1 desc1{};
                    if (SUCCEEDED(output6->GetDesc1(&desc1))) {
                        info.screenHdr = desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
                        info.maxNits = desc1.MaxLuminance;
                    }
                    output6->Release();
                }
            }
            output->Release();
        }
        adapter->Release();
    }
    factory->Release();
    if (info.valid) info.sdrWhite = WindowsSdrWhiteNits(info.device);
    return info;
}

std::mutex g_statusMutex;
DisplayStatus g_status;  // published copy for the menu

std::atomic<bool> g_captureRequested{false};

struct Frame {
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12Resource* backBuffer = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
    UINT64 fenceValue = 0;
};

struct Renderer {
    bool ready = false;
    bool failed = false;
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    IDXGISwapChain3* swapChain = nullptr;  // not owned
    ID3D12DescriptorHeap* rtvHeap = nullptr;
    ID3D12DescriptorHeap* srvHeap = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE fenceEvent = nullptr;
    UINT64 fenceCounter = 0;
    std::vector<Frame> frames;
    UINT rtvIncrement = 0;
    UINT srvIncrement = 0;
    std::vector<UINT> srvFree;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT width = 0;
    UINT height = 0;  // back buffer height (drives the UI scale)
    HWND hwnd = nullptr;
    void* chainIdentity = nullptr;  // IUnknown identity of swapChain, for the colour records
    OverlayCompositor comp;
    DisplayInfo display;
    bool displayStale = false;  // re-query the screen before the next overlay frame
    OutputMode mode = OutputMode::Sdr;
    const char* modeReason = nullptr;
    float paperWhite = kDefaultPaperWhite;
};
Renderer R;
constexpr UINT kSrvCapacity = 64;

template <class T>
void SafeRelease(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

// ------------------------------------------------------------------ GPU sync

void WaitForValue(UINT64 value) {
    if (!value || !R.fence) return;
    if (R.fence->GetCompletedValue() < value) {
        R.fence->SetEventOnCompletion(value, R.fenceEvent);
        WaitForSingleObject(R.fenceEvent, 2000);
    }
}

void WaitForGpuIdle() { WaitForValue(R.fenceCounter); }

// ------------------------------------------------------------------ render targets

void ReleaseRenderTargets() {
    WaitForGpuIdle();
    for (Frame& f : R.frames) SafeRelease(f.backBuffer);
}

bool CreateRenderTargets(IDXGISwapChain* sc) {
    DXGI_SWAP_CHAIN_DESC desc{};
    if (FAILED(sc->GetDesc(&desc))) return false;
    UINT count = desc.BufferCount;

    if (count != R.frames.size()) {
        // Buffer count changed (or first call): rebuild per-frame allocators and the RTV heap.
        WaitForGpuIdle();
        for (Frame& f : R.frames) {
            SafeRelease(f.backBuffer);
            SafeRelease(f.allocator);
        }
        SafeRelease(R.rtvHeap);
        R.frames.assign(count, Frame{});
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = count;
        if (FAILED(R.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&R.rtvHeap)))) return false;
        for (Frame& f : R.frames) {
            if (FAILED(R.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                        IID_PPV_ARGS(&f.allocator))))
                return false;
        }
    }

    D3D12_CPU_DESCRIPTOR_HANDLE handle = R.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0; i < count; ++i) {
        Frame& f = R.frames[i];
        if (FAILED(sc->GetBuffer(i, IID_PPV_ARGS(&f.backBuffer)))) return false;
        f.rtv = handle;
        D3D12_RENDER_TARGET_VIEW_DESC rtvDesc{};
        rtvDesc.Format = desc.BufferDesc.Format;
        rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        R.device->CreateRenderTargetView(f.backBuffer, &rtvDesc, f.rtv);
        handle.ptr += R.rtvIncrement;
    }
    R.format = desc.BufferDesc.Format;
    R.width = desc.BufferDesc.Width;
    R.height = desc.BufferDesc.Height;
    return true;
}

// ------------------------------------------------------------------ output mode

struct ModeChoice {
    OutputMode mode;
    const char* reason;
};

ModeChoice ChooseOutputMode() {
    switch (ui::HdrModeSetting()) {
        case 1: return {OutputMode::Sdr, "chosen in the menu"};
        case 2: return {OutputMode::Hdr10, "chosen in the menu"};
        case 3: return {OutputMode::ScRgb, "chosen in the menu"};
        default: break;
    }
    ChainColour rec = FindColourRecord(R.chainIdentity);
    if (rec.colourSpace >= 0) {
        if (rec.colourSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)
            return {OutputMode::Hdr10, "the game's swap chain colour space"};
        if (rec.colourSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709)
            return {OutputMode::ScRgb, "the game's swap chain colour space"};
        return {OutputMode::Sdr, "the game's swap chain colour space"};
    }
    if (R.format == DXGI_FORMAT_R16G16B16A16_FLOAT) return {OutputMode::ScRgb, "16-bit float back buffer"};
    if (R.format == DXGI_FORMAT_R10G10B10A2_UNORM && R.display.screenHdr) {
        if (rec.hdrMetadata == 1) return {OutputMode::Hdr10, "the game sends HDR10 metadata"};
        if (rec.hdrMetadata == 0) return {OutputMode::Sdr, "the game cleared its HDR metadata"};
        int setting = g_gameHdrSetting.load();
        if (setting == 0) return {OutputMode::Sdr, "HDR is off in the game's settings"};
        if (setting == 1) return {OutputMode::Hdr10, "HDR is on in the game's settings"};
        return {OutputMode::Hdr10, "HDR screen and 10-bit back buffer"};
    }
    return {OutputMode::Sdr, R.display.screenHdr ? "8-bit back buffer" : "SDR screen"};
}

float ChoosePaperWhite() {
    float nits = ui::HdrBrightnessSetting();  // 0 = automatic
    if (nits <= 0) nits = R.display.sdrWhite > 0 ? R.display.sdrWhite : kDefaultPaperWhite;
    return std::clamp(nits, 80.0f, 1000.0f);
}

void PublishStatus() {
    std::lock_guard<std::mutex> lock(g_statusMutex);
    g_status.width = R.width;
    g_status.height = R.height;
    g_status.format = static_cast<int>(R.format);
    g_status.mode = R.mode;
    g_status.reason = R.modeReason ? R.modeReason : "";
    g_status.paperWhite = R.paperWhite;
    g_status.windowsSdrWhite = R.display.sdrWhite;
    g_status.screenHdr = R.display.screenHdr;
}

// Render thread, render mutex held.
void UpdateOutputMode() {
    ModeChoice choice = ChooseOutputMode();
    float paperWhite = ChoosePaperWhite();
    if (choice.mode != R.mode || choice.reason != R.modeReason) {
        if (choice.mode == OutputMode::Sdr) Log("Overlay colour: SDR (%s)", choice.reason);
        else Log("Overlay colour: %s at %.0f nits (%s)", OutputModeName(choice.mode), paperWhite, choice.reason);
    }
    R.mode = choice.mode;
    R.modeReason = choice.reason;
    R.paperWhite = paperWhite;
    PublishStatus();
}

void RefreshDisplay() {
    DisplayInfo d = QueryDisplay(R.hwnd);
    bool changed = !R.display.valid || d.screenHdr != R.display.screenHdr ||
                   std::fabs(d.sdrWhite - R.display.sdrWhite) > 0.5f || wcscmp(d.device, R.display.device) != 0;
    R.display = d;
    if (!changed) return;
    if (!d.valid) Log("Could not find the screen the game window is on");
    else
        Log("Screen %s: %s, SDR content brightness %.0f nits, peak %.0f nits", Narrow(d.device).c_str(),
            d.screenHdr ? "HDR on" : "SDR", d.sdrWhite, d.maxNits);
}

// ------------------------------------------------------------------ frame capture

struct Capture {
    ID3D12Resource* buffer = nullptr;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
    UINT64 size = 0;
};

bool RecordCapture(ID3D12GraphicsCommandList* list, ID3D12Resource* backBuffer, Capture& cap) {
    D3D12_RESOURCE_DESC desc = backBuffer->GetDesc();
    UINT rows = 0;
    UINT64 rowBytes = 0;
    R.device->GetCopyableFootprints(&desc, 0, 1, 0, &cap.layout, &rows, &rowBytes, &cap.size);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = cap.size;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(R.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                 nullptr, IID_PPV_ARGS(&cap.buffer)))) {
        cap.buffer = nullptr;
        return false;
    }
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = backBuffer;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = cap.buffer;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = cap.layout;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = backBuffer;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    list->ResourceBarrier(1, &b);
    return true;
}

// After the copy was submitted: waits for it, then writes PBZHook\captures\frame-<time>.raw/.txt.
void SaveCapture(Capture& cap) {
    WaitForGpuIdle();
    void* data = nullptr;
    D3D12_RANGE readRange{0, static_cast<SIZE_T>(cap.size)};
    if (SUCCEEDED(cap.buffer->Map(0, &readRange, &data))) {
        std::wstring dir = HookDir() + L"captures\\";
        CreateDirectoryW(dir.c_str(), nullptr);
        time_t now = time(nullptr);
        tm local{};
        localtime_s(&local, &now);
        wchar_t stem[64];
        wcsftime(stem, 64, L"frame-%Y%m%d-%H%M%S", &local);
        std::wstring base = dir + stem;
        const D3D12_SUBRESOURCE_FOOTPRINT& fp = cap.layout.Footprint;
        if (FILE* f = _wfopen((base + L".raw").c_str(), L"wb")) {
            fwrite(static_cast<const char*>(data) + cap.layout.Offset, 1, static_cast<size_t>(fp.RowPitch) * fp.Height,
                   f);
            fclose(f);
        }
        if (FILE* f = _wfopen((base + L".txt").c_str(), L"w")) {
            fprintf(f, "width=%u\nheight=%u\nrowpitch=%u\nformat=%d\nmode=%s\npaperwhite=%.1f\n", fp.Width, fp.Height,
                    fp.RowPitch, static_cast<int>(fp.Format),
                    R.mode == OutputMode::Hdr10 ? "hdr10" : R.mode == OutputMode::ScRgb ? "scrgb" : "sdr",
                    R.paperWhite);
            fclose(f);
        }
        D3D12_RANGE nothingWritten{0, 0};
        cap.buffer->Unmap(0, &nothingWritten);
        Log("Frame captured: %s.raw (%ux%u, format %d, %s)", Narrow(base).c_str(), fp.Width, fp.Height,
            static_cast<int>(fp.Format), OutputModeName(R.mode));
    }
    SafeRelease(cap.buffer);
}

// Pixel bounds of everything ImGui drew this frame (empty if nothing).
D3D12_RECT OverlayBounds(const ImDrawData* dd, UINT width, UINT height) {
    D3D12_RECT r{0, 0, 0, 0};
    if (!dd || !dd->Valid || dd->TotalVtxCount == 0) return r;
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    for (int n = 0; n < dd->CmdListsCount; ++n) {
        for (const ImDrawVert& v : dd->CmdLists[n]->VtxBuffer) {
            x0 = std::min(x0, v.pos.x);
            y0 = std::min(y0, v.pos.y);
            x1 = std::max(x1, v.pos.x);
            y1 = std::max(y1, v.pos.y);
        }
    }
    auto clampTo = [](float v, UINT limit) {
        return static_cast<LONG>(std::clamp(v, 0.0f, static_cast<float>(limit)));
    };
    r.left = clampTo(std::floor(x0 - dd->DisplayPos.x) - 1, width);
    r.top = clampTo(std::floor(y0 - dd->DisplayPos.y) - 1, height);
    r.right = clampTo(std::ceil(x1 - dd->DisplayPos.x) + 1, width);
    r.bottom = clampTo(std::ceil(y1 - dd->DisplayPos.y) + 1, height);
    if (r.right <= r.left || r.bottom <= r.top) r = D3D12_RECT{0, 0, 0, 0};
    return r;
}

// ------------------------------------------------------------------ ImGui backend glue

void SrvAlloc(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu) {
    UINT index = 0;
    if (!R.srvFree.empty()) {
        index = R.srvFree.back();
        R.srvFree.pop_back();
    }
    D3D12_CPU_DESCRIPTOR_HANDLE c = R.srvHeap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE g = R.srvHeap->GetGPUDescriptorHandleForHeapStart();
    c.ptr += static_cast<SIZE_T>(index) * R.srvIncrement;
    g.ptr += static_cast<UINT64>(index) * R.srvIncrement;
    *cpu = c;
    *gpu = g;
}

void SrvFree(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12_GPU_DESCRIPTOR_HANDLE) {
    D3D12_CPU_DESCRIPTOR_HANDLE start = R.srvHeap->GetCPUDescriptorHandleForHeapStart();
    R.srvFree.push_back(static_cast<UINT>((cpu.ptr - start.ptr) / R.srvIncrement));
}

bool InitImGuiDx12() {
    ImGui_ImplDX12_InitInfo info;
    info.Device = R.device;
    info.CommandQueue = R.queue;
    info.NumFramesInFlight = static_cast<int>(R.frames.size());
    info.RTVFormat = OverlayCompositor::kUiFormat;  // ImGui draws into the compositor's texture
    info.DSVFormat = DXGI_FORMAT_UNKNOWN;
    info.SrvDescriptorHeap = R.srvHeap;
    info.SrvDescriptorAllocFn = SrvAlloc;
    info.SrvDescriptorFreeFn = SrvFree;
    return ImGui_ImplDX12_Init(&info);
}

// ------------------------------------------------------------------ input

// Presses and movement are kept from the game while the menu is open. Releases (key up,
// button up) still reach it, so a key held when the menu opened doesn't stay "stuck" down in
// the game (e.g. the character walking on by itself behind the menu).
bool IsBlockedInputMessage(UINT msg) {
    switch (msg) {
        case WM_INPUT:
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK:
        case WM_XBUTTONDOWN: case WM_XBUTTONDBLCLK:
        case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
        case WM_KEYDOWN: case WM_CHAR:
            return true;
        default:
            return false;
    }
}

// Mouse buttons go straight into ImGui instead of through ImGui_ImplWin32_WndProcHandler,
// which calls SetCapture/ReleaseCapture. The game manages mouse capture itself; releasing it
// behind the game's back both confuses the game and re-enters this window procedure.
bool FeedMouseButton(UINT msg, WPARAM wp) {
    int button = -1;
    bool down = false;
    switch (msg) {
        case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: button = 0; down = true; break;
        case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK: button = 1; down = true; break;
        case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK: button = 2; down = true; break;
        case WM_XBUTTONDOWN: case WM_XBUTTONDBLCLK:
            button = GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? 3 : 4;
            down = true;
            break;
        case WM_LBUTTONUP: button = 0; break;
        case WM_RBUTTONUP: button = 1; break;
        case WM_MBUTTONUP: button = 2; break;
        case WM_XBUTTONUP: button = GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? 3 : 4; break;
        default: return false;
    }
    ImGui::GetIO().AddMouseButtonEvent(button, down);
    return true;
}

LRESULT CALLBACK HookWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg != 0 && msg == gamethread::Message()) {
        gamethread::RunPending();  // plugin work that must run on the game thread
        return 0;
    }
    if (msg == WM_KEYDOWN && wp == ui::ToggleKey() && !(lp & (1 << 30))) {
        ui::Toggle();
        g_resetInput = true;
        return 0;
    }
    if (ui::IsMenuOpen()) {
        {
            // If this thread is already inside ImGui (a nested message), skip ImGui for this
            // message rather than deadlock; the game still gets it below.
            ImGuiLock lock;
            if (lock && ImGui::GetCurrentContext() && !FeedMouseButton(msg, wp))
                ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp);
        }
        if (IsBlockedInputMessage(msg)) {
            // WM_INPUT still needs DefWindowProc so Windows can free the raw-input buffer.
            return msg == WM_INPUT ? DefWindowProcW(hwnd, msg, wp, lp) : 0;
        }
    }
    return CallWindowProcW(g_origWndProc, hwnd, msg, wp, lp);
}

// ------------------------------------------------------------------ renderer setup

bool InitRenderer(IDXGISwapChain* sc) {
    // Let the queue table fill in for a few seconds before choosing.
    if (GetTickCount64() - g_hooksInstalledAt < 3000) return false;
    // Prefer the queue the presenting thread itself submits to (see t_lastDirectQueue).
    ID3D12CommandQueue* queue = t_lastDirectQueue;
    const char* source = "presenting thread's queue";
    if (!queue) {
        queue = g_capturedQueue.load();
        source = "first direct queue seen";
    }
    if (!queue) return false;  // wait until the game has submitted work on a direct queue
    Log("Choosing overlay queue %p (%s) for Present on thread %lu", static_cast<void*>(queue), source,
        GetCurrentThreadId());
    LogQueuesSeen();
    queue->AddRef();
    g_capturedQueue = queue;

    if (FAILED(sc->GetDevice(IID_PPV_ARGS(&R.device)))) {
        Log("Swap chain has no D3D12 device (game not running on DX12?)");
        R.failed = true;
        return false;
    }
    ID3D12Device* queueDevice = nullptr;
    queue->GetDevice(IID_PPV_ARGS(&queueDevice));
    bool sameDevice = queueDevice == R.device;
    SafeRelease(queueDevice);
    if (!sameDevice) {
        Log("Captured command queue belongs to another device; waiting for the next one");
        g_capturedQueue = nullptr;
        SafeRelease(R.device);
        return false;
    }
    R.queue = queue;
    if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&R.swapChain)))) {
        Log("IDXGISwapChain3 not available");
        R.failed = true;
        return false;
    }
    R.swapChain->Release();  // keep a borrowed pointer; the game owns the swap chain

    R.rtvIncrement = R.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    R.srvIncrement = R.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    D3D12_DESCRIPTOR_HEAP_DESC sd{};
    sd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    sd.NumDescriptors = kSrvCapacity;
    sd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(R.device->CreateDescriptorHeap(&sd, IID_PPV_ARGS(&R.srvHeap)))) return R.failed = true, false;
    for (UINT i = kSrvCapacity; i-- > 0;) R.srvFree.push_back(i);

    if (FAILED(R.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&R.fence)))) return R.failed = true, false;
    R.fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    if (!CreateRenderTargets(sc)) {
        Log("Failed to create render targets");
        return R.failed = true, false;
    }
    if (FAILED(R.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, R.frames[0].allocator, nullptr,
                                           IID_PPV_ARGS(&R.list)))) {
        return R.failed = true, false;
    }
    R.list->Close();
    if (!R.comp.Init(R.device) || !R.comp.SetTarget(R.width, R.height, R.format)) {
        Log("Overlay compositor failed to start; overlay disabled");
        return R.failed = true, false;
    }

    DXGI_SWAP_CHAIN_DESC desc{};
    sc->GetDesc(&desc);
    R.hwnd = desc.OutputWindow;
    R.chainIdentity = Identity(sc);
    RefreshDisplay();

    ImGuiLock lock;
    if (!lock) {
        Log("Present called from inside ImGui on the same thread; overlay disabled");
        return R.failed = true, false;
    }
    ImGuiContext* context = ImGui::CreateContext();
    ui::OnContextCreated(context, desc.BufferDesc.Height);
    if (!ImGui_ImplWin32_Init(R.hwnd) || !InitImGuiDx12()) {
        Log("ImGui backend init failed");
        return R.failed = true, false;
    }
    g_origWndProc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(R.hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(HookWndProc)));
    gamethread::SetWindow(R.hwnd);

    Log("Overlay ready: %ux%u, %u buffers, format %d", desc.BufferDesc.Width, desc.BufferDesc.Height,
        desc.BufferCount, static_cast<int>(R.format));
    R.ready = true;
    return true;
}

void RenderOverlay(IDXGISwapChain* sc) {
    if (R.failed) return;
    if (!R.ready && !InitRenderer(sc)) return;
    if (!ui::WantsToDraw() && !g_captureRequested.load()) return;
    if (R.swapChain != sc) return;  // another swap chain (e.g. a secondary window)
    std::unique_lock<std::timed_mutex> renderLock(g_renderMutex, std::chrono::milliseconds(20));
    if (!renderLock.owns_lock() || !R.ready || R.failed) return;  // resize in progress: skip this frame

    HRESULT removed = R.device->GetDeviceRemovedReason();
    if (removed != S_OK) {
        Log("Device removed (reason %08lx) before drawing; overlay disabled", static_cast<unsigned long>(removed));
        R.failed = true;
        return;
    }

    // Follow the presenting thread's queue if it changes (e.g. frame generation recreated it).
    ID3D12CommandQueue* presentQueue = t_lastDirectQueue;
    if (presentQueue && presentQueue != R.queue) {
        ID3D12Device* qd = nullptr;
        presentQueue->GetDevice(IID_PPV_ARGS(&qd));
        bool same = qd == R.device;
        SafeRelease(qd);
        if (same) {
            WaitForValue(R.fenceCounter);  // finish our work on the old queue first
            Log("Presenting queue changed %p -> %p (thread %lu); following it", static_cast<void*>(R.queue),
                static_cast<void*>(presentQueue), GetCurrentThreadId());
            presentQueue->AddRef();
            R.queue = presentQueue;
        }
    }

    UINT index = R.swapChain->GetCurrentBackBufferIndex();
    if (index >= R.frames.size() || !R.frames[index].backBuffer) return;
    Frame& f = R.frames[index];
    WaitForValue(f.fenceValue);

    D3D12_RECT box{0, 0, 0, 0};
    {
        ImGuiLock lock;
        if (!lock) return;  // re-entered on this thread: skip this frame's overlay
        ImGuiIO& io = ImGui::GetIO();
        if (g_resetInput.exchange(false)) {
            // Keys/buttons pressed or released while the menu was closed never reached ImGui.
            io.ClearEventsQueue();
            io.ClearInputKeys();
            io.ClearInputMouse();
        }
        if (ui::FontsNeedRebuild(R.height)) {
            // Resolution or UI scale changed: rebuild the font atlas at the new pixel size.
            // The backend recreates its font texture in the next NewFrame.
            WaitForGpuIdle();
            ImGui_ImplDX12_InvalidateDeviceObjects();
            ui::RebuildFonts(R.height);
        }
        ImGui_ImplDX12_NewFrame();
        ImGui_ImplWin32_NewFrame();
        io.MouseDrawCursor = ui::IsMenuOpen();
        ImGui::NewFrame();
        ui::Draw();
        ImGui::Render();
        box = OverlayBounds(ImGui::GetDrawData(), R.width, R.height);
    }

    bool capture = g_captureRequested.exchange(false);
    bool draw = box.right > box.left && R.comp.HasTarget();
    if (!draw && !capture) return;

    if (R.displayStale) {
        R.displayStale = false;
        RefreshDisplay();
    }
    UpdateOutputMode();
    if (draw && R.comp.NeedsSceneCopy(R.mode)) {
        WaitForGpuIdle();  // the compositor's descriptors may still be in use by earlier frames
        R.comp.CreateSceneCopy();
    }

    f.allocator->Reset();
    R.list->Reset(f.allocator, nullptr);
    if (draw) {
        // ImGui renders into the compositor's 8-bit texture, which is then blended onto the
        // back buffer in the back buffer's own colour encoding (see overlay_composite.h).
        R.comp.BeginUi(R.list, box);
        R.list->SetDescriptorHeaps(1, &R.srvHeap);
        ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), R.list);
        R.comp.Composite(R.list, f.backBuffer, f.rtv, box, R.mode, R.paperWhite);
    }
    Capture cap;
    if (capture && !RecordCapture(R.list, f.backBuffer, cap)) Log("Frame capture failed");
    R.list->Close();

    ID3D12CommandList* lists[] = {R.list};
    oExecuteCommandLists(R.queue, 1, lists);
    R.queue->Signal(R.fence, ++R.fenceCounter);
    f.fenceValue = R.fenceCounter;
    if (cap.buffer) SaveCapture(cap);
}

// ------------------------------------------------------------------ hooks

// All hooks are vtable patches on the shared DXGI swap chain / D3D12 queue vtables, not inline
// patches: RivaTuner (and similar overlays) inline-hook Present/ResizeBuffers and restore the
// original bytes when they re-hook, which silently removed inline hooks. The o* pointers are the
// original functions themselves, so calling them never goes through another tool's trampoline.
// t_inPresent keeps us to one draw per frame if DXGI routes Present through Present1 internally.

void CheckPresentResult(HRESULT hr) {
    static std::atomic<bool> logged{false};
    if ((hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) && !logged.exchange(true))
        Log("Present returned %08lx; device removed reason %08lx", static_cast<unsigned long>(hr),
            R.device ? static_cast<unsigned long>(R.device->GetDeviceRemovedReason()) : 0ul);
}

HRESULT STDMETHODCALLTYPE HkPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    ++g_nPresent;
    if (t_inPresent) return oPresent(sc, sync, flags);
    t_inPresent = true;
    if (!(flags & DXGI_PRESENT_TEST)) RenderOverlay(sc);
    HRESULT hr = oPresent(sc, sync, flags);
    t_inPresent = false;
    CheckPresentResult(hr);
    return hr;
}

HRESULT STDMETHODCALLTYPE HkPresent1(IDXGISwapChain1* sc, UINT sync, UINT flags,
                                     const DXGI_PRESENT_PARAMETERS* params) {
    ++g_nPresent1;
    if (t_inPresent) return oPresent1(sc, sync, flags, params);
    t_inPresent = true;
    if (!(flags & DXGI_PRESENT_TEST)) RenderOverlay(sc);
    HRESULT hr = oPresent1(sc, sync, flags, params);
    t_inPresent = false;
    CheckPresentResult(hr);
    return hr;
}

bool PatchVTableSlot(void** vtable, int slot, void* hook, void** original) {
    DWORD old = 0;
    if (!VirtualProtect(&vtable[slot], sizeof(void*), PAGE_READWRITE, &old)) return false;
    *original = vtable[slot];
    vtable[slot] = hook;
    VirtualProtect(&vtable[slot], sizeof(void*), old, &old);
    return true;
}

void AfterResize(IDXGISwapChain* sc, HRESULT hr) {
    if (!R.ready || FAILED(hr)) return;
    if (!CreateRenderTargets(sc)) {
        Log("Recreating render targets after resize failed; overlay disabled");
        R.failed = true;
        return;
    }
    // ImGui always renders into the compositor's 8-bit texture, so a new back buffer format
    // (HDR switched on or off) only changes the compositor's target.
    if (!R.comp.SetTarget(R.width, R.height, R.format)) {
        Log("Resizing the overlay texture failed; overlay disabled");
        R.failed = true;
        return;
    }
    DXGI_SWAP_CHAIN_DESC desc{};
    sc->GetDesc(&desc);
    Log("Swap chain resized: %ux%u, %u buffers, format %d", desc.BufferDesc.Width, desc.BufferDesc.Height,
        desc.BufferCount, static_cast<int>(R.format));
    // A display mode change or a move to another screen also resizes. Queried later, from
    // Present: DXGI calls are best kept out of the game's own ResizeBuffers.
    R.displayStale = true;
}

thread_local bool t_inResize = false;

HRESULT STDMETHODCALLTYPE HkResizeBuffers(IDXGISwapChain* sc, UINT count, UINT w, UINT h, DXGI_FORMAT fmt,
                                          UINT flags) {
    if (t_inResize) return oResizeBuffers(sc, count, w, h, fmt, flags);
    t_inResize = true;
    std::unique_lock<std::timed_mutex> renderLock(g_renderMutex);
    bool ours = R.ready && R.swapChain == sc;
    if (ours) ReleaseRenderTargets();  // the swap chain refuses to resize while we hold buffers
    HRESULT hr = oResizeBuffers(sc, count, w, h, fmt, flags);
    if (ours) AfterResize(sc, hr);
    t_inResize = false;
    return hr;
}

HRESULT STDMETHODCALLTYPE HkResizeBuffers1(IDXGISwapChain3* sc, UINT count, UINT w, UINT h, DXGI_FORMAT fmt,
                                           UINT flags, const UINT* mask, IUnknown* const* queues) {
    if (t_inResize) return oResizeBuffers1(sc, count, w, h, fmt, flags, mask, queues);
    t_inResize = true;
    std::unique_lock<std::timed_mutex> renderLock(g_renderMutex);
    bool ours = R.ready && R.swapChain == sc;
    if (ours) ReleaseRenderTargets();
    HRESULT hr = oResizeBuffers1(sc, count, w, h, fmt, flags, mask, queues);
    if (ours) AfterResize(sc, hr);
    t_inResize = false;
    return hr;
}

void STDMETHODCALLTYPE HkExecuteCommandLists(ID3D12CommandQueue* queue, UINT n, ID3D12CommandList* const* lists) {
    ++g_nExecute;
    if (queue != t_lastDirectQueue && queue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) NoteQueue(queue);
    if (!g_capturedQueue.load()) {
        D3D12_COMMAND_QUEUE_DESC desc = queue->GetDesc();
        if (desc.Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
            ++g_nExecuteDirect;
            ID3D12CommandQueue* expected = nullptr;
            if (g_capturedQueue.compare_exchange_strong(expected, queue)) queue->AddRef();
        }
    }
    oExecuteCommandLists(queue, n, lists);
}

// ------------------------------------------------------------------ vtable discovery

LRESULT CALLBACK DummyWndProc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }

struct VTables {
    void* present = nullptr;
    void* present1 = nullptr;
    void* resizeBuffers = nullptr;
    void* resizeBuffers1 = nullptr;
    void* executeCommandLists = nullptr;
    void** swapChainVtbl = nullptr;
    void** queueVtbl = nullptr;
    bool hasSwapChain4 = false;  // the vtable extends to IDXGISwapChain4 (SetHDRMetaData)
};

bool GetVTables(VTables& out) {
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = DummyWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"PBZOverlayDummy";
    RegisterClassExW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr,
                                wc.hInstance, nullptr);
    if (!hwnd) return false;

    bool ok = false;
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    IDXGIFactory2* factory = nullptr;
    IDXGISwapChain1* sc = nullptr;
    do {
        if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) break;
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) break;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) break;
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = 64;
        sd.Height = 64;
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        if (FAILED(factory->CreateSwapChainForHwnd(queue, hwnd, &sd, nullptr, nullptr, &sc))) break;

        void** scVt = *reinterpret_cast<void***>(sc);
        void** qVt = *reinterpret_cast<void***>(queue);
        out.present = scVt[kSlotPresent];
        out.resizeBuffers = scVt[kSlotResizeBuffers];
        out.present1 = scVt[kSlotPresent1];
        out.resizeBuffers1 = scVt[kSlotResizeBuffers1];
        out.executeCommandLists = qVt[kSlotExecuteCommandLists];
        out.swapChainVtbl = scVt;
        out.queueVtbl = qVt;
        IDXGISwapChain4* sc4 = nullptr;
        if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc4))) && sc4) {
            out.hasSwapChain4 = *reinterpret_cast<void***>(sc4) == scVt;
            sc4->Release();
        }
        ok = true;
    } while (false);

    SafeRelease(sc);
    SafeRelease(factory);
    SafeRelease(queue);
    SafeRelease(device);
    DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return ok;
}

HWND FindGameWindow() {
    struct Ctx {
        DWORD pid;
        HWND found;
    } ctx{GetCurrentProcessId(), nullptr};
    EnumWindows(
        [](HWND h, LPARAM p) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(p);
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            if (pid != c->pid || !IsWindowVisible(h)) return TRUE;
            wchar_t cls[64]{};
            GetClassNameW(h, cls, 64);
            if (wcscmp(cls, L"UnrealWindow") == 0) {
                c->found = h;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    return ctx.found;
}

}  // namespace

bool WaitForGameRenderer() {
    // Creating our own D3D12 device before the game would pin the D3D12 runtime version and
    // could break the game's own Agility SDK (D3D12\x64\D3D12Core.dll). So wait for the game.
    for (int i = 0; i < 600; ++i) {  // up to 5 minutes
        if (GetModuleHandleW(L"d3d12.dll") && GetModuleHandleW(L"D3D12Core.dll") && FindGameWindow()) {
            Log("Game window and DirectX 12 detected");
            Sleep(3000);
            return true;
        }
        Sleep(500);
    }
    return false;
}

bool InstallDx12Hooks() {
    VTables vt;
    if (!GetVTables(vt)) {
        Log("Could not create a probe swap chain to locate DXGI/D3D12 functions");
        return false;
    }
    // Install the queue hook first so the queue table is filled before Present needs it.
    g_hooksInstalledAt = GetTickCount64();
    void** sv = vt.swapChainVtbl;
    bool ok = PatchVTableSlot(vt.queueVtbl, kSlotExecuteCommandLists, reinterpret_cast<void*>(HkExecuteCommandLists),
                              reinterpret_cast<void**>(&oExecuteCommandLists)) &&
              PatchVTableSlot(sv, kSlotResizeBuffers, reinterpret_cast<void*>(HkResizeBuffers),
                              reinterpret_cast<void**>(&oResizeBuffers)) &&
              PatchVTableSlot(sv, kSlotResizeBuffers1, reinterpret_cast<void*>(HkResizeBuffers1),
                              reinterpret_cast<void**>(&oResizeBuffers1)) &&
              PatchVTableSlot(sv, kSlotPresent1, reinterpret_cast<void*>(HkPresent1),
                              reinterpret_cast<void**>(&oPresent1)) &&
              PatchVTableSlot(sv, kSlotPresent, reinterpret_cast<void*>(HkPresent), reinterpret_cast<void**>(&oPresent));
    if (!ok) {
        Log("Could not patch the DXGI/D3D12 vtables");
        return false;
    }
    // Colour-space notifications (HDR detection); the overlay works without them.
    bool colourHooks = PatchVTableSlot(sv, kSlotSetColorSpace1, reinterpret_cast<void*>(HkSetColorSpace1),
                                       reinterpret_cast<void**>(&oSetColorSpace1));
    if (vt.hasSwapChain4)
        colourHooks = PatchVTableSlot(sv, kSlotSetHDRMetaData, reinterpret_cast<void*>(HkSetHDRMetaData),
                                      reinterpret_cast<void**>(&oSetHDRMetaData)) &&
                      colourHooks;
    if (!colourHooks) Log("Could not hook the swap chain's colour-space calls; HDR is detected from the screen");
    auto moduleOf = [](void* p) {
        static char buf[5][MAX_PATH];
        static int slot = 0;
        char* out = buf[slot++ % 5];
        HMODULE m = nullptr;
        out[0] = 0;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               static_cast<const char*>(p), &m)) {
            char path[MAX_PATH];
            GetModuleFileNameA(m, path, MAX_PATH);
            const char* name = strrchr(path, '\\');
            snprintf(out, MAX_PATH, "%s+0x%llx", name ? name + 1 : path,
                     static_cast<unsigned long long>(static_cast<char*>(p) - reinterpret_cast<char*>(m)));
        }
        return out;
    };
    Log("DirectX 12 vtable hooks installed: swap chain vtable %s (Present -> %s), queue vtable %s "
        "(ExecuteCommandLists -> %s)",
        moduleOf(vt.swapChainVtbl), moduleOf(reinterpret_cast<void*>(oPresent)), moduleOf(vt.queueVtbl),
        moduleOf(reinterpret_cast<void*>(oExecuteCommandLists)));
    return true;
}

void LogHookStats() {
    Log("Hook calls: Present=%llu Present1=%llu", static_cast<unsigned long long>(g_nPresent.load()),
        static_cast<unsigned long long>(g_nPresent1.load()));
    Log("  ExecuteCommandLists=%llu (direct queue seen=%llu), queue captured=%s, overlay ready=%s",
        static_cast<unsigned long long>(g_nExecute.load()), static_cast<unsigned long long>(g_nExecuteDirect.load()),
        g_capturedQueue.load() ? "yes" : "no", R.ready ? "yes" : (R.failed ? "failed" : "no"));
}

DisplayStatus GetDisplayStatus() {
    std::lock_guard<std::mutex> lock(g_statusMutex);
    return g_status;
}

void SetGameHdrSetting(int value) {
    if (g_gameHdrSetting.exchange(value) != value) Log("The game's HDR setting is %s", value ? "on" : "off");
}

void RequestCapture() { g_captureRequested = true; }

}  // namespace pbz
