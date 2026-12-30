#pragma once
// Draws the overlay into its own 8-bit texture, then blends that texture onto the game's back
// buffer.
//
// ImGui blends and anti-aliases in sRGB-encoded 8-bit colour. Drawn straight into an HDR back
// buffer its colours are read as HDR10 (PQ curve) or scRGB (linear light) values: white text comes
// out at thousands of nits and the soft edge pixels of every glyph land on the steep part of the
// curve, so text looks hard and jagged. Here ImGui renders exactly as it would on an SDR screen, and
// the composite converts the result to the back buffer's encoding at a chosen brightness ("paper
// white"), blending it over the scene the way an SDR screen would show it.
#include <windows.h>
#include <d3d12.h>

namespace pbz {

enum class OutputMode { Sdr = 0, Hdr10 = 1, ScRgb = 2 };
const char* OutputModeName(OutputMode mode);

class OverlayCompositor {
public:
    static constexpr DXGI_FORMAT kUiFormat = DXGI_FORMAT_R8G8B8A8_UNORM;  // ImGui renders into this

    bool Init(ID3D12Device* device);  // shaders, root signature, descriptor heaps
    void Shutdown();

    // Sizes the overlay texture to the back buffer. Call only while the GPU isn't using it.
    bool SetTarget(UINT width, UINT height, DXGI_FORMAT backBufferFormat);
    void ReleaseTarget();
    bool HasTarget() const { return ui_ != nullptr; }

    // The HDR composite reads a copy of the scene under the overlay. Created on first use; call
    // CreateSceneCopy only while the GPU isn't using this compositor's descriptors.
    bool NeedsSceneCopy(OutputMode mode) const { return mode != OutputMode::Sdr && !scene_; }
    bool CreateSceneCopy();

    // 1. Before ImGui renders: makes the overlay texture the render target, cleared inside `box`.
    void BeginUi(ID3D12GraphicsCommandList* list, const D3D12_RECT& box);
    // 2. After: blends the overlay texture onto the back buffer inside `box`. The back buffer must
    //    be in the PRESENT (common) state, and is left in it.
    void Composite(ID3D12GraphicsCommandList* list, ID3D12Resource* backBuffer,
                   D3D12_CPU_DESCRIPTOR_HANDLE backBufferRtv, const D3D12_RECT& box, OutputMode mode,
                   float paperWhiteNits);

private:
    ID3D12PipelineState* Pipeline(bool hdr);
    void WriteSceneDescriptor();

    ID3D12Device* device_ = nullptr;
    ID3D12RootSignature* root_ = nullptr;
    ID3DBlob* vs_ = nullptr;
    ID3DBlob* psSdr_ = nullptr;
    ID3DBlob* psHdr_ = nullptr;
    ID3D12PipelineState* psoSdr_ = nullptr;
    ID3D12PipelineState* psoHdr_ = nullptr;
    DXGI_FORMAT psoFormat_ = DXGI_FORMAT_UNKNOWN;
    ID3D12DescriptorHeap* rtvHeap_ = nullptr;  // overlay texture
    ID3D12DescriptorHeap* srvHeap_ = nullptr;  // shader visible: t0 overlay texture, t1 scene copy
    UINT srvIncrement_ = 0;
    ID3D12Resource* ui_ = nullptr;
    ID3D12Resource* scene_ = nullptr;
    UINT width_ = 0, height_ = 0;
    DXGI_FORMAT backFormat_ = DXGI_FORMAT_UNKNOWN;
    bool loggedPsoFailure_ = false;
};

}  // namespace pbz
