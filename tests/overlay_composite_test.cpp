// Offline check of the overlay compositor (engine/overlay_composite.cpp), on the WARP software
// rasterizer so it needs neither the game nor a GPU: draws an ImGui panel styled like the PBZ Hook
// menu over a synthetic scene in SDR, HDR10 and scRGB back buffers, both through the compositor
// ("new") and straight into the back buffer as before ("old"), and saves every result as raw pixels
// plus a .txt description, like the engine's "capture" command. tools/capture_to_png.py turns them
// into PNGs; HDR ones are shown as an SDR screen would show them (paper white = white).
//
// The scene stays within SDR range (0..paper white) except a bright "sun" left of the panel, so
// the HDR results, viewed that way, should match the SDR reference.
//
// Usage: overlay_composite_test.exe <output folder>
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "imgui.h"
#include "imgui_impl_dx12.h"
#include "overlay_composite.h"

namespace pbz {
void Log(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
}
}  // namespace pbz

using pbz::OutputMode;
using pbz::OverlayCompositor;

namespace {

constexpr UINT W = 760, H = 460;
constexpr float kPaperWhite = 200.0f;

#define CHECK(expr)                                                                \
    do {                                                                           \
        HRESULT hr_ = (expr);                                                      \
        if (FAILED(hr_)) {                                                         \
            printf("FAILED %08lx: %s (line %d)\n", (unsigned long)hr_, #expr, __LINE__); \
            exit(1);                                                               \
        }                                                                          \
    } while (0)

struct Gpu {
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    UINT64 value = 0;
    HANDLE event = nullptr;
    ID3D12DescriptorHeap* srvHeap = nullptr;  // ImGui's font texture
    ID3D12DescriptorHeap* rtvHeap = nullptr;  // the back buffer

    void Submit() {
        CHECK(list->Close());
        ID3D12CommandList* lists[] = {list};
        queue->ExecuteCommandLists(1, lists);
        CHECK(queue->Signal(fence, ++value));
        CHECK(fence->SetEventOnCompletion(value, event));
        WaitForSingleObject(event, INFINITE);
        CHECK(alloc->Reset());
        CHECK(list->Reset(alloc, nullptr));
    }
} G;

// ------------------------------------------------------------------ colour helpers

float SrgbEncode(float l) {
    l = std::clamp(l, 0.0f, 1.0f);
    return l <= 0.0031308f ? l * 12.92f : 1.055f * std::pow(l, 1.0f / 2.4f) - 0.055f;
}

float PqEncode(float y) {  // nits / 10000
    const float m1 = 0.1593017578125f, m2 = 78.84375f, c1 = 0.8359375f, c2 = 18.8515625f, c3 = 18.6875f;
    float p = std::pow(std::clamp(y, 0.0f, 1.0f), m1);
    return std::pow((c1 + c2 * p) / (1.0f + c3 * p), m2);
}

uint16_t ToHalf(float f) {  // enough for a test scene: no denormals, no NaN
    uint32_t x;
    std::memcpy(&x, &f, 4);
    uint32_t sign = (x >> 16) & 0x8000;
    int32_t exp = static_cast<int32_t>((x >> 23) & 0xff) - 127 + 15;
    uint32_t mant = x & 0x7fffff;
    if (exp <= 0) return static_cast<uint16_t>(sign);
    if (exp >= 31) return static_cast<uint16_t>(sign | 0x7c00);
    uint32_t h = sign | (static_cast<uint32_t>(exp) << 10) | (mant >> 13);
    if (mant & 0x1000) ++h;
    return static_cast<uint16_t>(h);
}

// Scene light (BT.709 primaries, 1.0 = paper white) at a pixel.
void SceneAt(UINT x, UINT y, float rgb[3]) {
    float v = static_cast<float>(x) / (W - 1);  // grey ramp 0..1 (SDR range)
    rgb[0] = rgb[1] = rgb[2] = v * v;
    if (y < 70) {  // colour bars along the top, under the panel's header
        static const float bars[7][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {1, 1, 0}, {0, 1, 1}, {1, 0, 1}, {1, 1, 1}};
        const float* c = bars[(x * 7) / W];
        for (int i = 0; i < 3; ++i) rgb[i] = c[i] * 0.8f;
    }
    if (((x / 24) + (y / 24)) % 2 == 0 && y >= 70) {  // checkerboard, so translucency shows
        for (int i = 0; i < 3; ++i) rgb[i] *= 0.6f;
    }
    float dx = static_cast<float>(x) - 150.0f, dy = static_cast<float>(y) - 300.0f;
    if (dx * dx + dy * dy < 60.0f * 60.0f) rgb[0] = rgb[1] = rgb[2] = 10.0f;  // 2000-nit sun (HDR only)
}

// ------------------------------------------------------------------ back buffer

ID3D12Resource* CreateBackBuffer(DXGI_FORMAT format) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = W;
    d.Height = H;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ID3D12Resource* r = nullptr;
    CHECK(G.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                            IID_PPV_ARGS(&r)));
    return r;
}

ID3D12Resource* CreateBuffer(D3D12_HEAP_TYPE type, UINT64 size, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = type;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = size;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* r = nullptr;
    CHECK(G.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r)));
    return r;
}

void Barrier(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    G.list->ResourceBarrier(1, &b);
}

void FillScene(ID3D12Resource* bb, DXGI_FORMAT format) {
    D3D12_RESOURCE_DESC desc = bb->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 total = 0;
    G.device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, nullptr, nullptr, &total);
    ID3D12Resource* upload = CreateBuffer(D3D12_HEAP_TYPE_UPLOAD, total, D3D12_RESOURCE_STATE_GENERIC_READ);
    uint8_t* data = nullptr;
    CHECK(upload->Map(0, nullptr, reinterpret_cast<void**>(&data)));
    static const float k709To2020[3][3] = {
        {0.6274040f, 0.3292820f, 0.0433136f}, {0.0690970f, 0.9195400f, 0.0113612f}, {0.0163916f, 0.0880132f, 0.8955950f}};
    for (UINT y = 0; y < H; ++y) {
        uint8_t* row = data + fp.Offset + static_cast<size_t>(y) * fp.Footprint.RowPitch;
        for (UINT x = 0; x < W; ++x) {
            float c[3];
            SceneAt(x, y, c);
            if (format == DXGI_FORMAT_R8G8B8A8_UNORM) {
                for (int i = 0; i < 3; ++i) row[x * 4 + i] = static_cast<uint8_t>(std::lround(SrgbEncode(c[i]) * 255));
                row[x * 4 + 3] = 255;
            } else if (format == DXGI_FORMAT_R10G10B10A2_UNORM) {
                uint32_t v[3];
                for (int i = 0; i < 3; ++i) {
                    float l = k709To2020[i][0] * c[0] + k709To2020[i][1] * c[1] + k709To2020[i][2] * c[2];
                    v[i] = static_cast<uint32_t>(std::lround(PqEncode(l * kPaperWhite / 10000.0f) * 1023));
                }
                uint32_t packed = v[0] | (v[1] << 10) | (v[2] << 20) | (3u << 30);
                std::memcpy(row + x * 4, &packed, 4);
            } else {  // R16G16B16A16_FLOAT, scRGB: 1.0 = 80 nits
                uint16_t h[4];
                for (int i = 0; i < 3; ++i) h[i] = ToHalf(c[i] * kPaperWhite / 80.0f);
                h[3] = ToHalf(1.0f);
                std::memcpy(row + x * 8, h, 8);
            }
        }
    }
    upload->Unmap(0, nullptr);
    Barrier(bb, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = bb;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = upload;
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint = fp;
    G.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    Barrier(bb, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    G.Submit();
    upload->Release();
}

void SaveBackBuffer(ID3D12Resource* bb, const std::string& path, const char* mode) {
    D3D12_RESOURCE_DESC desc = bb->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 total = 0;
    G.device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, nullptr, nullptr, &total);
    ID3D12Resource* rb = CreateBuffer(D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);
    Barrier(bb, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = rb;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = bb;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    G.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    Barrier(bb, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    G.Submit();
    uint8_t* data = nullptr;
    CHECK(rb->Map(0, nullptr, reinterpret_cast<void**>(&data)));
    FILE* f = fopen((path + ".raw").c_str(), "wb");
    fwrite(data + fp.Offset, 1, static_cast<size_t>(fp.Footprint.RowPitch) * H, f);
    fclose(f);
    f = fopen((path + ".txt").c_str(), "w");
    fprintf(f, "width=%u\nheight=%u\nrowpitch=%u\nformat=%d\nmode=%s\npaperwhite=%.1f\n", W, H, fp.Footprint.RowPitch,
            static_cast<int>(desc.Format), mode, kPaperWhite);
    fclose(f);
    rb->Unmap(0, nullptr);
    rb->Release();
}

// ------------------------------------------------------------------ ImGui

void SrvAlloc(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu) {
    *cpu = G.srvHeap->GetCPUDescriptorHandleForHeapStart();
    *gpu = G.srvHeap->GetGPUDescriptorHandleForHeapStart();
}
void SrvFree(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_GPU_DESCRIPTOR_HANDLE) {}

void InitImGuiBackend(DXGI_FORMAT rtvFormat) {
    ImGui_ImplDX12_InitInfo info;
    info.Device = G.device;
    info.CommandQueue = G.queue;
    info.NumFramesInFlight = 1;
    info.RTVFormat = rtvFormat;
    info.DSVFormat = DXGI_FORMAT_UNKNOWN;
    info.SrvDescriptorHeap = G.srvHeap;
    info.SrvDescriptorAllocFn = SrvAlloc;
    info.SrvDescriptorFreeFn = SrvFree;
    if (!ImGui_ImplDX12_Init(&info)) {
        printf("ImGui_ImplDX12_Init failed\n");
        exit(1);
    }
}

ImFont* g_bold = nullptr;

void SetupStyle() {  // the colours of engine/ui.cpp's ApplyStyle
    ImGuiStyle& st = ImGui::GetStyle();
    ImGui::StyleColorsDark(&st);
    st.WindowRounding = 4;
    st.FrameRounding = 3;
    st.GrabRounding = 3;
    st.TabRounding = 3;
    st.WindowBorderSize = 1;
    st.WindowPadding = ImVec2(10, 10);
    st.FramePadding = ImVec2(6, 3);
    st.ItemSpacing = ImVec2(8, 5);
    st.SeparatorTextBorderSize = 2;
    ImVec4* c = st.Colors;
    c[ImGuiCol_Text] = ImVec4(0.93f, 0.93f, 0.93f, 1.00f);
    c[ImGuiCol_TextDisabled] = ImVec4(0.45f, 0.45f, 0.48f, 1.00f);
    c[ImGuiCol_WindowBg] = ImVec4(0.05f, 0.05f, 0.06f, 0.94f);
    c[ImGuiCol_Border] = ImVec4(0.45f, 0.12f, 0.15f, 0.60f);
    c[ImGuiCol_FrameBg] = ImVec4(0.14f, 0.14f, 0.16f, 1.00f);
    c[ImGuiCol_CheckMark] = ImVec4(0.98f, 0.36f, 0.40f, 1.00f);
    c[ImGuiCol_SliderGrab] = ImVec4(0.80f, 0.20f, 0.25f, 1.00f);
    c[ImGuiCol_Button] = ImVec4(0.20f, 0.20f, 0.23f, 1.00f);
    c[ImGuiCol_Header] = ImVec4(0.20f, 0.08f, 0.10f, 1.00f);
    c[ImGuiCol_Separator] = ImVec4(0.40f, 0.13f, 0.16f, 0.80f);
    c[ImGuiCol_Tab] = ImVec4(0.13f, 0.13f, 0.15f, 1.00f);
    c[ImGuiCol_TabSelected] = ImVec4(0.45f, 0.09f, 0.13f, 1.00f);
    c[ImGuiCol_TabSelectedOverline] = ImVec4(0.96f, 0.80f, 0.42f, 1.0f);
}

// A panel like the PBZ Hook menu (header banner, tabs, rows of options) and a toast beside it.
void BuildFrame() {
    ImGui_ImplDX12_NewFrame();
    ImGui::NewFrame();
    const ImVec4 gold(0.96f, 0.80f, 0.42f, 1.0f), accent(0.62f, 0.09f, 0.13f, 1.0f);
    ImGui::SetNextWindowPos(ImVec2(W - 24.0f, 24.0f), ImGuiCond_Always, ImVec2(1, 0));
    ImGui::SetNextWindowSize(ImVec2(400, 0));
    ImGui::Begin("##menu", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoSavedSettings);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    float w = ImGui::GetContentRegionAvail().x, h = 40;
    ImU32 left = ImGui::GetColorU32(accent), right = ImGui::GetColorU32(ImVec4(0.22f, 0.03f, 0.06f, 1.0f));
    dl->AddRectFilledMultiColor(p, ImVec2(p.x + w, p.y + h), left, right, right, left);
    dl->AddRectFilled(ImVec2(p.x, p.y + h - 2), ImVec2(p.x + w, p.y + h), ImGui::GetColorU32(gold));
    dl->AddText(g_bold, g_bold->FontSize * 1.1f, ImVec2(p.x + 10, p.y + 10), ImGui::GetColorU32(gold), "PBZ HOOK");
    dl->AddText(ImVec2(p.x + w - 150, p.y + 11), ImGui::GetColorU32(ImVec4(1, 1, 1, 0.75f)), "Phantom Blade Zero");
    ImGui::Dummy(ImVec2(w, h));
    if (ImGui::BeginTabBar("##tabs")) {
        if (ImGui::BeginTabItem("Trainer")) {
            ImGui::SeparatorText("Player");
            static bool god = true, sha = false, stealth = true;
            ImGui::Checkbox("God Mode", &god);
            ImGui::SameLine(320);
            ImGui::TextDisabled("Num 1");
            ImGui::Checkbox("Infinite Sha-Chi", &sha);
            ImGui::SameLine(320);
            ImGui::TextDisabled("Num 2");
            ImGui::Checkbox("Stealth Mode", &stealth);
            ImGui::SameLine(320);
            ImGui::TextDisabled("Num 3");
            static float damage = 2.5f;
            ImGui::SetNextItemWidth(200);
            ImGui::SliderFloat("Damage multiplier", &damage, 0.1f, 10.0f, "%.1fx");
            ImGui::SeparatorText("Text");
            ImGui::TextWrapped("The quick brown fox jumps over the lazy dog. 0123456789 ilI1| WMW @#& ~");
            ImGui::TextColored(gold, "Gold text: Teleport slot 1 saved");
            ImGui::Button("Teleport to waypoint");
            ImGui::SameLine();
            ImGui::Button("Undo");
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("PBZ Hook")) ImGui::EndTabItem();
        ImGui::EndTabBar();
    }
    ImGui::End();

    ImGui::SetNextWindowPos(ImVec2(W - 24.0f - 400 - 12, 24.0f), ImGuiCond_Always, ImVec2(1, 0));
    ImGui::SetNextWindowBgAlpha(0.88f);
    ImGui::Begin("##toast", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                     ImGuiWindowFlags_NoSavedSettings);
    ImGui::TextUnformatted("God Mode: ON");
    ImGui::End();
    ImGui::Render();
}

void PrepareFrames() {  // auto-sized windows settle over the first frames
    for (int i = 0; i < 3; ++i) BuildFrame();
}

D3D12_RECT Bounds(const ImDrawData* dd) {  // as OverlayBounds in dx12_hook.cpp
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    for (int n = 0; n < dd->CmdListsCount; ++n)
        for (const ImDrawVert& v : dd->CmdLists[n]->VtxBuffer) {
            x0 = std::min(x0, v.pos.x);
            y0 = std::min(y0, v.pos.y);
            x1 = std::max(x1, v.pos.x);
            y1 = std::max(y1, v.pos.y);
        }
    auto c = [](float v, UINT lim) { return static_cast<LONG>(std::clamp(v, 0.0f, static_cast<float>(lim))); };
    return D3D12_RECT{c(std::floor(x0) - 1, W), c(std::floor(y0) - 1, H), c(std::ceil(x1) + 1, W),
                      c(std::ceil(y1) + 1, H)};
}

struct Case {
    const char* name;
    DXGI_FORMAT format;
    bool composite;
    OutputMode mode;
};

}  // namespace

int main(int argc, char** argv) {
    std::string out = argc > 1 ? argv[1] : ".";
    CreateDirectoryA(out.c_str(), nullptr);

    IDXGIFactory4* factory = nullptr;
    CHECK(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
    IDXGIAdapter* warp = nullptr;
    CHECK(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)));
    CHECK(D3D12CreateDevice(warp, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&G.device)));
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    CHECK(G.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&G.queue)));
    CHECK(G.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&G.alloc)));
    CHECK(G.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, G.alloc, nullptr, IID_PPV_ARGS(&G.list)));
    CHECK(G.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&G.fence)));
    G.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 4;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    CHECK(G.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&G.srvHeap)));
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = 1;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    CHECK(G.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&G.rtvHeap)));

    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = ImVec2(static_cast<float>(W), static_cast<float>(H));
    io.DeltaTime = 1.0f / 60;
    ImFontConfig cfg;  // as engine/ui.cpp AddFont
    cfg.OversampleH = 2;
    cfg.OversampleV = 1;
    if (!io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf", 17.0f, &cfg)) {
        printf("Segoe UI not found\n");
        return 1;
    }
    g_bold = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeuib.ttf", 17.0f, &cfg);
    if (!g_bold) g_bold = io.Fonts->Fonts[0];
    SetupStyle();

    OverlayCompositor comp;
    if (!comp.Init(G.device)) {
        printf("compositor Init failed\n");
        return 1;
    }

    const Case cases[] = {
        {"sdr-old", DXGI_FORMAT_R8G8B8A8_UNORM, false, OutputMode::Sdr},
        {"sdr-new", DXGI_FORMAT_R8G8B8A8_UNORM, true, OutputMode::Sdr},
        {"hdr10-old", DXGI_FORMAT_R10G10B10A2_UNORM, false, OutputMode::Hdr10},
        {"hdr10-new", DXGI_FORMAT_R10G10B10A2_UNORM, true, OutputMode::Hdr10},
        {"scrgb-old", DXGI_FORMAT_R16G16B16A16_FLOAT, false, OutputMode::ScRgb},
        {"scrgb-new", DXGI_FORMAT_R16G16B16A16_FLOAT, true, OutputMode::ScRgb},
    };
    for (const Case& c : cases) {
        ID3D12Resource* bb = CreateBackBuffer(c.format);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = G.rtvHeap->GetCPUDescriptorHandleForHeapStart();
        G.device->CreateRenderTargetView(bb, nullptr, rtv);
        FillScene(bb, c.format);

        InitImGuiBackend(c.composite ? OverlayCompositor::kUiFormat : c.format);
        PrepareFrames();
        ImDrawData* dd = ImGui::GetDrawData();
        if (c.composite) {
            if (!comp.SetTarget(W, H, c.format) || (comp.NeedsSceneCopy(c.mode) && !comp.CreateSceneCopy())) {
                printf("compositor target failed\n");
                return 1;
            }
            D3D12_RECT box = Bounds(dd);
            comp.BeginUi(G.list, box);
            G.list->SetDescriptorHeaps(1, &G.srvHeap);
            ImGui_ImplDX12_RenderDrawData(dd, G.list);
            comp.Composite(G.list, bb, rtv, box, c.mode, kPaperWhite);
        } else {
            Barrier(bb, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
            G.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            G.list->SetDescriptorHeaps(1, &G.srvHeap);
            ImGui_ImplDX12_RenderDrawData(dd, G.list);
            Barrier(bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
        }
        G.Submit();
        const char* mode = c.mode == OutputMode::Hdr10 ? "hdr10" : c.mode == OutputMode::ScRgb ? "scrgb" : "sdr";
        SaveBackBuffer(bb, out + "\\" + c.name, mode);
        HRESULT removed = G.device->GetDeviceRemovedReason();
        printf("%-10s %s\n", c.name, removed == S_OK ? "ok" : "DEVICE REMOVED");
        if (removed != S_OK) return 1;
        ImGui_ImplDX12_Shutdown();
        bb->Release();
    }
    comp.Shutdown();
    ImGui::DestroyContext();
    printf("ALL CASES RENDERED\n");
    return 0;
}
