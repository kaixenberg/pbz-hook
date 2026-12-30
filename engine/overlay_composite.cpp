#include "overlay_composite.h"

#include <d3dcompiler.h>

#include <cstring>

#include "log.h"

namespace pbz {
namespace {

// One full-screen triangle; the scissor rectangle keeps the work to the overlay's bounds.
const char kShaderSource[] = R"hlsl(
Texture2D<float4> uiTex : register(t0);     // overlay: premultiplied, sRGB-encoded
Texture2D<float4> sceneTex : register(t1);  // copy of the back buffer (HDR only)
cbuffer Params : register(b0) {
    uint mode;          // 1 = HDR10 (PQ, BT.2020), 2 = scRGB (linear BT.709, 1.0 = 80 nits)
    float paperWhite;   // nits for overlay white
    uint2 unused;
};

float4 VSMain(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

// SDR: fixed-function blending does "premultiplied over", the same result as ImGui drawing
// straight into the back buffer.
float4 PSSdr(float4 pos : SV_Position) : SV_Target {
    return uiTex.Load(int3(pos.xy, 0));
}

static const float3x3 k709To2020 = {
    0.6274040, 0.3292820, 0.0433136,
    0.0690970, 0.9195400, 0.0113612,
    0.0163916, 0.0880132, 0.8955950 };
static const float3x3 k2020To709 = {
     1.6604910, -0.5876411, -0.0728499,
    -0.1245505,  1.1328999, -0.0083494,
    -0.0181508, -0.1005789,  1.1187297 };

float3 SrgbToLinear(float3 c) {  // also above 1.0, for highlights
    c = max(c, 0.0);
    return lerp(c / 12.92, pow((c + 0.055) / 1.055, 2.4), step(0.04045, c));
}
float3 LinearToSrgb(float3 l) {
    l = max(l, 0.0);
    return lerp(l * 12.92, 1.055 * pow(l, 1.0 / 2.4) - 0.055, step(0.0031308, l));
}

static const float kM1 = 0.1593017578125, kM2 = 78.84375;
static const float kC1 = 0.8359375, kC2 = 18.8515625, kC3 = 18.6875;
float3 PqToLinear(float3 e) {  // -> nits / 10000
    float3 p = pow(saturate(e), 1.0 / kM2);
    return pow(max(p - kC1, 0.0) / (kC2 - kC3 * p), 1.0 / kM1);
}
float3 LinearToPq(float3 y) {  // nits / 10000 ->
    float3 p = pow(saturate(y), kM1);
    return pow((kC1 + kC2 * p) / (1.0 + kC3 * p), kM2);
}

// HDR: both layers become BT.2020 light relative to paper white, are blended in a gamma-encoded
// space (as ImGui blends on an SDR screen, so panels and soft edges look the same), then encoded
// for the back buffer. Pixels the overlay doesn't cover are left untouched.
float4 PSHdr(float4 pos : SV_Position) : SV_Target {
    int3 p = int3(pos.xy, 0);
    float4 ui = uiTex.Load(p);
    if (ui.a <= 0.0) discard;
    float4 scene = sceneTex.Load(p);
    float3 sceneLin = mode == 1 ? PqToLinear(scene.rgb) * (10000.0 / paperWhite)
                                : mul(k709To2020, scene.rgb) * (80.0 / paperWhite);
    float3 uiLin = mul(k709To2020, SrgbToLinear(saturate(ui.rgb / ui.a)));
    float3 blended = LinearToSrgb(uiLin) * ui.a + LinearToSrgb(sceneLin) * (1.0 - ui.a);
    float3 outLin = SrgbToLinear(blended);
    float3 rgb = mode == 1 ? LinearToPq(outLin * (paperWhite / 10000.0))
                           : mul(k2020To709, outLin) * (paperWhite / 80.0);
    return float4(rgb, scene.a);
}
)hlsl";

template <class T>
void SafeRelease(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

ID3DBlob* Compile(const char* entry, const char* target) {
    ID3DBlob* code = nullptr;
    ID3DBlob* errors = nullptr;
    HRESULT hr = D3DCompile(kShaderSource, sizeof(kShaderSource) - 1, "pbz_overlay_composite", nullptr, nullptr, entry,
                            target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
    if (FAILED(hr)) {
        Log("Overlay shader %s failed to compile (%08lx): %s", entry, static_cast<unsigned long>(hr),
            errors ? static_cast<const char*>(errors->GetBufferPointer()) : "no details");
        SafeRelease(code);
    }
    SafeRelease(errors);
    return code;
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    return b;
}

D3D12_RESOURCE_DESC TextureDesc(UINT width, UINT height, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = width;
    d.Height = height;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d.Flags = flags;
    return d;
}

D3D12_SHADER_RESOURCE_VIEW_DESC SrvDesc(DXGI_FORMAT format) {
    D3D12_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = format;
    d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Texture2D.MipLevels = 1;
    return d;
}

}  // namespace

const char* OutputModeName(OutputMode mode) {
    switch (mode) {
        case OutputMode::Hdr10: return "HDR10";
        case OutputMode::ScRgb: return "scRGB HDR";
        default: return "SDR";
    }
}

bool OverlayCompositor::Init(ID3D12Device* device) {
    device_ = device;
    vs_ = Compile("VSMain", "vs_5_0");
    psSdr_ = Compile("PSSdr", "ps_5_0");
    psHdr_ = Compile("PSHdr", "ps_5_0");
    if (!vs_ || !psSdr_ || !psHdr_) return false;

    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 2;
    range.BaseShaderRegister = 0;
    range.OffsetInDescriptorsFromTableStart = 0;
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable.NumDescriptorRanges = 1;
    params[0].DescriptorTable.pDescriptorRanges = &range;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants.ShaderRegister = 0;
    params[1].Constants.Num32BitValues = 4;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rs{};
    rs.NumParameters = 2;
    rs.pParameters = params;
    rs.Flags = D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS |
               D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS |
               D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS;
    ID3DBlob* blob = nullptr;
    ID3DBlob* errors = nullptr;
    HRESULT hr = D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors);
    if (SUCCEEDED(hr))
        hr = device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root_));
    SafeRelease(blob);
    SafeRelease(errors);
    if (FAILED(hr)) {
        Log("Overlay compositor: root signature failed (%08lx)", static_cast<unsigned long>(hr));
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = 1;
    if (FAILED(device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap_)))) return false;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 2;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srvHeap_)))) return false;
    srvIncrement_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return true;
}

void OverlayCompositor::Shutdown() {
    ReleaseTarget();
    SafeRelease(psoSdr_);
    SafeRelease(psoHdr_);
    SafeRelease(root_);
    SafeRelease(vs_);
    SafeRelease(psSdr_);
    SafeRelease(psHdr_);
    SafeRelease(rtvHeap_);
    SafeRelease(srvHeap_);
    psoFormat_ = DXGI_FORMAT_UNKNOWN;
    device_ = nullptr;
}

void OverlayCompositor::ReleaseTarget() {
    SafeRelease(ui_);
    SafeRelease(scene_);
    width_ = height_ = 0;
}

bool OverlayCompositor::SetTarget(UINT width, UINT height, DXGI_FORMAT backBufferFormat) {
    if (!device_ || !width || !height) return false;
    if (ui_ && width == width_ && height == height_ && backBufferFormat == backFormat_) return true;
    bool hadScene = scene_ != nullptr;
    ReleaseTarget();
    width_ = width;
    height_ = height;
    backFormat_ = backBufferFormat;

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc = TextureDesc(width, height, kUiFormat, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    D3D12_CLEAR_VALUE clear{};
    clear.Format = kUiFormat;
    HRESULT hr = device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                  D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &clear, IID_PPV_ARGS(&ui_));
    if (FAILED(hr)) {
        Log("Overlay compositor: could not create the %ux%u overlay texture (%08lx)", width, height,
            static_cast<unsigned long>(hr));
        ui_ = nullptr;
        return false;
    }
    device_->CreateRenderTargetView(ui_, nullptr, rtvHeap_->GetCPUDescriptorHandleForHeapStart());
    D3D12_SHADER_RESOURCE_VIEW_DESC srv = SrvDesc(kUiFormat);
    device_->CreateShaderResourceView(ui_, &srv, srvHeap_->GetCPUDescriptorHandleForHeapStart());
    if (hadScene) CreateSceneCopy();
    else WriteSceneDescriptor();  // null view until HDR needs the copy
    return true;
}

void OverlayCompositor::WriteSceneDescriptor() {
    D3D12_CPU_DESCRIPTOR_HANDLE h = srvHeap_->GetCPUDescriptorHandleForHeapStart();
    h.ptr += srvIncrement_;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv = SrvDesc(backFormat_ != DXGI_FORMAT_UNKNOWN ? backFormat_ : kUiFormat);
    device_->CreateShaderResourceView(scene_, &srv, h);  // scene_ may be null: a null descriptor
}

bool OverlayCompositor::CreateSceneCopy() {
    if (scene_) return true;
    if (!ui_) return false;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc = TextureDesc(width_, height_, backFormat_, D3D12_RESOURCE_FLAG_NONE);
    HRESULT hr = device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                  D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&scene_));
    if (FAILED(hr)) {
        Log("Overlay compositor: could not create the scene copy (%08lx)", static_cast<unsigned long>(hr));
        scene_ = nullptr;
        return false;
    }
    WriteSceneDescriptor();
    return true;
}

ID3D12PipelineState* OverlayCompositor::Pipeline(bool hdr) {
    if (psoFormat_ != backFormat_) {
        SafeRelease(psoSdr_);
        SafeRelease(psoHdr_);
        psoFormat_ = backFormat_;
    }
    ID3D12PipelineState*& pso = hdr ? psoHdr_ : psoSdr_;
    if (pso) return pso;
    ID3DBlob* ps = hdr ? psHdr_ : psSdr_;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root_;
    d.VS.pShaderBytecode = vs_->GetBufferPointer();
    d.VS.BytecodeLength = vs_->GetBufferSize();
    d.PS.pShaderBytecode = ps->GetBufferPointer();
    d.PS.BytecodeLength = ps->GetBufferSize();
    D3D12_RENDER_TARGET_BLEND_DESC& rt = d.BlendState.RenderTarget[0];
    rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    rt.LogicOp = D3D12_LOGIC_OP_NOOP;
    if (!hdr) {
        rt.BlendEnable = TRUE;
        rt.SrcBlend = D3D12_BLEND_ONE;
        rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        rt.BlendOp = D3D12_BLEND_OP_ADD;
        rt.SrcBlendAlpha = D3D12_BLEND_ZERO;  // keep the back buffer's alpha
        rt.DestBlendAlpha = D3D12_BLEND_ONE;
        rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    }
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.DepthStencilState.DepthEnable = FALSE;
    d.DepthStencilState.StencilEnable = FALSE;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = backFormat_;
    d.SampleDesc.Count = 1;
    HRESULT hr = device_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
    if (FAILED(hr)) {
        pso = nullptr;
        if (!loggedPsoFailure_) {
            loggedPsoFailure_ = true;
            Log("Overlay compositor: pipeline for back buffer format %d failed (%08lx)", static_cast<int>(backFormat_),
                static_cast<unsigned long>(hr));
        }
    }
    return pso;
}

void OverlayCompositor::BeginUi(ID3D12GraphicsCommandList* list, const D3D12_RECT& box) {
    D3D12_RESOURCE_BARRIER b =
        Transition(ui_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    list->ResourceBarrier(1, &b);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap_->GetCPUDescriptorHandleForHeapStart();
    const float transparent[4] = {0, 0, 0, 0};
    list->ClearRenderTargetView(rtv, transparent, 1, &box);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
}

void OverlayCompositor::Composite(ID3D12GraphicsCommandList* list, ID3D12Resource* backBuffer,
                                  D3D12_CPU_DESCRIPTOR_HANDLE backBufferRtv, const D3D12_RECT& box, OutputMode mode,
                                  float paperWhiteNits) {
    const bool hdr = mode != OutputMode::Sdr && scene_;  // without the scene copy: SDR blending
    D3D12_RESOURCE_BARRIER b[3];
    b[0] = Transition(ui_, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (hdr) {
        b[1] = Transition(backBuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
        b[2] = Transition(scene_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        list->ResourceBarrier(3, b);
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = scene_;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = backBuffer;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        D3D12_BOX region{static_cast<UINT>(box.left), static_cast<UINT>(box.top), 0,
                         static_cast<UINT>(box.right), static_cast<UINT>(box.bottom), 1};
        list->CopyTextureRegion(&dst, region.left, region.top, 0, &src, &region);
        b[0] = Transition(backBuffer, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        b[1] = Transition(scene_, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        list->ResourceBarrier(2, b);
    } else {
        b[1] = Transition(backBuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        list->ResourceBarrier(2, b);
    }

    if (ID3D12PipelineState* pso = Pipeline(hdr)) {
        list->OMSetRenderTargets(1, &backBufferRtv, FALSE, nullptr);
        list->SetGraphicsRootSignature(root_);
        list->SetPipelineState(pso);
        list->SetDescriptorHeaps(1, &srvHeap_);
        list->SetGraphicsRootDescriptorTable(0, srvHeap_->GetGPUDescriptorHandleForHeapStart());
        UINT constants[4] = {static_cast<UINT>(mode), 0, 0, 0};
        std::memcpy(&constants[1], &paperWhiteNits, sizeof(float));
        list->SetGraphicsRoot32BitConstants(1, 4, constants, 0);
        D3D12_VIEWPORT vp{0, 0, static_cast<float>(width_), static_cast<float>(height_), 0, 1};
        list->RSSetViewports(1, &vp);
        list->RSSetScissorRects(1, &box);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->DrawInstanced(3, 1, 0, 0);
    }

    b[0] = Transition(backBuffer, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    list->ResourceBarrier(1, b);
}

}  // namespace pbz
