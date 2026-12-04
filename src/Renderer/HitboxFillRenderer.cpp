#include "Renderer/HitboxFillRenderer.hpp"

#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstring>

#pragma comment(lib, "d3dcompiler")

namespace Render {
namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kNearPlane = 0.05f;
constexpr int kCapsuleSlices = 20;
constexpr int kCapsuleCapRings = 6;

template <typename T>
void SafeRelease(T*& ptr) {
    if (ptr) {
        ptr->Release();
        ptr = nullptr;
    }
}

bool AllFinite(const float* values, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        if (!std::isfinite(values[i]))
            return false;
    }
    return true;
}

constexpr const char* kHitboxVertexShaderSource = R"hlsl(
cbuffer HitboxCB : register(b0) {
    float4 cViewRowX;
    float4 cViewRowY;
    float4 cViewRowW;
    float4 cParams; // (ndcOffsetX, ndcOffsetY, nearPlane, 0)
};

struct VS_INPUT {
    float3 normal    : POSITION0;
    float  endWeight : TEXCOORD0;
    float3 worldA    : TEXCOORD1;
    float3 worldB    : TEXCOORD2;
    float3 worldU    : TEXCOORD3;
    float3 worldAxis : TEXCOORD4;
    float3 worldW    : TEXCOORD5;
    float4 color     : COLOR0;
};

struct PS_INPUT {
    float4 pos : SV_POSITION;
    float4 col : COLOR0;
};

PS_INPUT main(VS_INPUT input) {
    PS_INPUT output;
    float3 center = lerp(input.worldA, input.worldB, input.endWeight);
    float3 worldPos = center
                    + input.worldU * input.normal.x
                    + input.worldAxis * input.normal.y
                    + input.worldW * input.normal.z;
    float4 wp = float4(worldPos, 1.0f);
    float clipX = dot(wp, cViewRowX);
    float clipY = dot(wp, cViewRowY);
    float clipW = dot(wp, cViewRowW);
    clipX += cParams.x * clipW;
    clipY += cParams.y * clipW;
    output.pos = float4(clipX, clipY, cParams.z, clipW);
    output.col = input.color;
    return output;
}
)hlsl";

constexpr const char* kHitboxPixelShaderSource = R"hlsl(
struct PS_INPUT {
    float4 pos : SV_POSITION;
    float4 col : COLOR0;
};

float4 main(PS_INPUT input) : SV_TARGET {
    return input.col;
}
)hlsl";

} // namespace

Hitbox3DFillRenderer::~Hitbox3DFillRenderer() {
    Shutdown();
}

bool Hitbox3DFillRenderer::IsFiniteInstance(const Instance& inst) {
    return AllFinite(inst.worldA, 3) &&
           AllFinite(inst.worldB, 3) &&
           AllFinite(inst.worldU, 3) &&
           AllFinite(inst.worldAxis, 3) &&
           AllFinite(inst.worldW, 3) &&
           AllFinite(inst.color, 4) &&
           inst.color[3] > 0.0f;
}

bool Hitbox3DFillRenderer::Initialize(ID3D11Device* device, ID3D11DeviceContext* context) {
    Shutdown();
    if (!device || !context)
        return false;

    m_device = device;
    m_context = context;

    if (!CreatePipelineObjects() || !CreateUnitCapsuleMesh()) {
        Shutdown();
        return false;
    }

    m_ready = true;
    return true;
}

void Hitbox3DFillRenderer::Shutdown() {
    ReleaseDepthStencil();
    SafeRelease(m_colorPassState);
    SafeRelease(m_depthPrepassState);
    SafeRelease(m_colorBlendState);
    SafeRelease(m_depthOnlyBlendState);
    SafeRelease(m_rasterizerState);
    SafeRelease(m_instanceBuffer);
    SafeRelease(m_meshIndexBuffer);
    SafeRelease(m_meshVertexBuffer);
    SafeRelease(m_constantBuffer);
    SafeRelease(m_inputLayout);
    SafeRelease(m_pixelShader);
    SafeRelease(m_vertexShader);

    m_device = nullptr;
    m_context = nullptr;
    m_indexCount = 0;
    m_instanceCapacity = 0;
    m_ready = false;
    m_hasFrameView = false;
    m_nonCritical.clear();
    m_critical.clear();
    m_uploadScratch.clear();
}

bool Hitbox3DFillRenderer::CreatePipelineObjects() {
    ID3DBlob* vsBlob = nullptr;
    ID3DBlob* psBlob = nullptr;

    HRESULT hr = D3DCompile(
        kHitboxVertexShaderSource, std::strlen(kHitboxVertexShaderSource),
        nullptr, nullptr, nullptr, "main", "vs_4_0", 0, 0, &vsBlob, nullptr);
    if (FAILED(hr) || !vsBlob)
        return false;

    hr = m_device->CreateVertexShader(
        vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &m_vertexShader);
    if (FAILED(hr) || !m_vertexShader) {
        SafeRelease(vsBlob);
        return false;
    }

    const D3D11_INPUT_ELEMENT_DESC layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,
            static_cast<UINT>(offsetof(Vertex, nx)), D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32_FLOAT, 0,
            static_cast<UINT>(offsetof(Vertex, endWeight)), D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 1, DXGI_FORMAT_R32G32B32_FLOAT, 1,
            static_cast<UINT>(offsetof(Instance, worldA)), D3D11_INPUT_PER_INSTANCE_DATA, 1},
        {"TEXCOORD", 2, DXGI_FORMAT_R32G32B32_FLOAT, 1,
            static_cast<UINT>(offsetof(Instance, worldB)), D3D11_INPUT_PER_INSTANCE_DATA, 1},
        {"TEXCOORD", 3, DXGI_FORMAT_R32G32B32_FLOAT, 1,
            static_cast<UINT>(offsetof(Instance, worldU)), D3D11_INPUT_PER_INSTANCE_DATA, 1},
        {"TEXCOORD", 4, DXGI_FORMAT_R32G32B32_FLOAT, 1,
            static_cast<UINT>(offsetof(Instance, worldAxis)), D3D11_INPUT_PER_INSTANCE_DATA, 1},
        {"TEXCOORD", 5, DXGI_FORMAT_R32G32B32_FLOAT, 1,
            static_cast<UINT>(offsetof(Instance, worldW)), D3D11_INPUT_PER_INSTANCE_DATA, 1},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1,
            static_cast<UINT>(offsetof(Instance, color)), D3D11_INPUT_PER_INSTANCE_DATA, 1},
    };
    hr = m_device->CreateInputLayout(
        layout, static_cast<UINT>(std::size(layout)),
        vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), &m_inputLayout);
    SafeRelease(vsBlob);
    if (FAILED(hr) || !m_inputLayout)
        return false;

    hr = D3DCompile(
        kHitboxPixelShaderSource, std::strlen(kHitboxPixelShaderSource),
        nullptr, nullptr, nullptr, "main", "ps_4_0", 0, 0, &psBlob, nullptr);
    if (FAILED(hr) || !psBlob)
        return false;

    hr = m_device->CreatePixelShader(
        psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &m_pixelShader);
    SafeRelease(psBlob);
    if (FAILED(hr) || !m_pixelShader)
        return false;

    {
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = sizeof(ViewConstantBuffer);
        desc.Usage = D3D11_USAGE_DYNAMIC;
        desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(m_device->CreateBuffer(&desc, nullptr, &m_constantBuffer)))
            return false;
    }

    {
        D3D11_RASTERIZER_DESC desc{};
        desc.FillMode = D3D11_FILL_SOLID;
        // Closed convex meshes are resolved by Reverse-Z depth; CULL_NONE keeps
        // mirrored or negatively scaled rigs watertight without winding issues.
        desc.CullMode = D3D11_CULL_NONE;
        desc.ScissorEnable = FALSE;
        desc.DepthClipEnable = TRUE;
        if (FAILED(m_device->CreateRasterizerState(&desc, &m_rasterizerState)))
            return false;
    }

    {
        D3D11_BLEND_DESC desc{};
        desc.RenderTarget[0].BlendEnable = FALSE;
        desc.RenderTarget[0].RenderTargetWriteMask = 0;
        if (FAILED(m_device->CreateBlendState(&desc, &m_depthOnlyBlendState)))
            return false;
    }

    {
        // Match ImGui DX11 blend mode so both DirectComposition premultiplied
        // transparent canvases and opaque black fuser canvases match exactly.
        D3D11_BLEND_DESC desc{};
        desc.RenderTarget[0].BlendEnable = TRUE;
        desc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        desc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        desc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        desc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        desc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        desc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(m_device->CreateBlendState(&desc, &m_colorBlendState)))
            return false;
    }

    {
        D3D11_DEPTH_STENCIL_DESC desc{};
        desc.DepthEnable = TRUE;
        desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
        desc.DepthFunc = D3D11_COMPARISON_GREATER; // Reverse-Z: closer surface has larger z_ndc
        desc.StencilEnable = FALSE;
        if (FAILED(m_device->CreateDepthStencilState(&desc, &m_depthPrepassState)))
            return false;
    }

    {
        D3D11_DEPTH_STENCIL_DESC desc{};
        desc.DepthEnable = TRUE;
        desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        desc.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;
        desc.StencilEnable = TRUE;
        desc.StencilReadMask = 0xFF;
        desc.StencilWriteMask = 0xFF;
        desc.FrontFace.StencilFunc = D3D11_COMPARISON_NOT_EQUAL; // Pass only while stencil != 1
        desc.FrontFace.StencilPassOp = D3D11_STENCIL_OP_REPLACE; // Mark pixel drawn with ref=1
        desc.FrontFace.StencilFailOp = D3D11_STENCIL_OP_KEEP;
        desc.FrontFace.StencilDepthFailOp = D3D11_STENCIL_OP_KEEP;
        desc.BackFace = desc.FrontFace;
        if (FAILED(m_device->CreateDepthStencilState(&desc, &m_colorPassState)))
            return false;
    }

    return true;
}

bool Hitbox3DFillRenderer::CreateUnitCapsuleMesh() {
    std::vector<Vertex> vertices;
    std::vector<uint16_t> indices;

    const int ringVerts = kCapsuleSlices + 1;
    const int totalRings = 2 * (kCapsuleCapRings + 1);
    vertices.reserve(static_cast<size_t>(totalRings) * ringVerts);
    indices.reserve(static_cast<size_t>(totalRings - 1) * kCapsuleSlices * 6);

    auto appendRing = [&](float phi, float endWeight) {
        const float sinP = std::sin(phi);
        const float cosP = std::cos(phi);
        for (int s = 0; s <= kCapsuleSlices; ++s) {
            const float theta = (2.0f * kPi * static_cast<float>(s)) / static_cast<float>(kCapsuleSlices);
            vertices.push_back(Vertex{
                cosP * std::cos(theta),
                sinP,
                cosP * std::sin(theta),
                endWeight,
            });
        }
    };

    // Bottom hemisphere: south pole (-pi/2) to bottom equator (0), anchored at A (endWeight=0).
    for (int r = 0; r <= kCapsuleCapRings; ++r) {
        const float t = static_cast<float>(r) / static_cast<float>(kCapsuleCapRings);
        appendRing(-0.5f * kPi + 0.5f * kPi * t, 0.0f);
    }
    // Top hemisphere: top equator (0) to north pole (+pi/2), anchored at B (endWeight=1).
    // The strip between ring kCapsuleCapRings and kCapsuleCapRings+1 forms the cylinder body.
    for (int r = 0; r <= kCapsuleCapRings; ++r) {
        const float t = static_cast<float>(r) / static_cast<float>(kCapsuleCapRings);
        appendRing(0.5f * kPi * t, 1.0f);
    }

    for (int row = 0; row < totalRings - 1; ++row) {
        const uint16_t rowStart = static_cast<uint16_t>(row * ringVerts);
        const uint16_t nextStart = static_cast<uint16_t>((row + 1) * ringVerts);
        for (int s = 0; s < kCapsuleSlices; ++s) {
            const uint16_t v00 = static_cast<uint16_t>(rowStart + s);
            const uint16_t v01 = static_cast<uint16_t>(rowStart + s + 1);
            const uint16_t v10 = static_cast<uint16_t>(nextStart + s);
            const uint16_t v11 = static_cast<uint16_t>(nextStart + s + 1);
            indices.push_back(v00);
            indices.push_back(v10);
            indices.push_back(v11);
            indices.push_back(v00);
            indices.push_back(v11);
            indices.push_back(v01);
        }
    }

    m_indexCount = static_cast<UINT>(indices.size());

    {
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = static_cast<UINT>(vertices.size() * sizeof(Vertex));
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        D3D11_SUBRESOURCE_DATA initData{vertices.data(), 0, 0};
        if (FAILED(m_device->CreateBuffer(&desc, &initData, &m_meshVertexBuffer)))
            return false;
    }

    {
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = static_cast<UINT>(indices.size() * sizeof(uint16_t));
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
        D3D11_SUBRESOURCE_DATA initData{indices.data(), 0, 0};
        if (FAILED(m_device->CreateBuffer(&desc, &initData, &m_meshIndexBuffer)))
            return false;
    }

    return true;
}

bool Hitbox3DFillRenderer::EnsureInstanceBuffer(size_t requiredInstances) {
    if (requiredInstances <= m_instanceCapacity && m_instanceBuffer)
        return true;

    const size_t prevCapacity = m_instanceCapacity;
    SafeRelease(m_instanceBuffer);
    m_instanceCapacity = 0;

    const size_t nextCapacity = (std::max)(requiredInstances, (std::max)(size_t{256}, prevCapacity * 2));
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = static_cast<UINT>(nextCapacity * sizeof(Instance));
    desc.Usage = D3D11_USAGE_DYNAMIC;
    desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(m_device->CreateBuffer(&desc, nullptr, &m_instanceBuffer)) || !m_instanceBuffer)
        return false;

    m_instanceCapacity = nextCapacity;
    return true;
}

void Hitbox3DFillRenderer::ReleaseDepthStencil() {
    SafeRelease(m_depthStencilView);
    SafeRelease(m_depthStencilTexture);
    m_dsvWidth = 0;
    m_dsvHeight = 0;
    m_dsvSampleCount = 0;
    m_dsvSampleQuality = 0;
}

bool Hitbox3DFillRenderer::EnsureDepthStencil(UINT width, UINT height, const DXGI_SAMPLE_DESC& sampleDesc) {
    if (width == 0 || height == 0)
        return false;
    if (m_depthStencilView &&
        m_dsvWidth == width &&
        m_dsvHeight == height &&
        m_dsvSampleCount == sampleDesc.Count &&
        m_dsvSampleQuality == sampleDesc.Quality) {
        return true;
    }

    ReleaseDepthStencil();

    const DXGI_FORMAT formats[] = {
        DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
        DXGI_FORMAT_D24_UNORM_S8_UINT,
    };

    for (DXGI_FORMAT fmt : formats) {
        D3D11_TEXTURE2D_DESC texDesc{};
        texDesc.Width = width;
        texDesc.Height = height;
        texDesc.MipLevels = 1;
        texDesc.ArraySize = 1;
        texDesc.Format = fmt;
        texDesc.SampleDesc = sampleDesc;
        texDesc.Usage = D3D11_USAGE_DEFAULT;
        texDesc.BindFlags = D3D11_BIND_DEPTH_STENCIL;

        ID3D11Texture2D* tex = nullptr;
        if (FAILED(m_device->CreateTexture2D(&texDesc, nullptr, &tex)) || !tex)
            continue;

        ID3D11DepthStencilView* dsv = nullptr;
        if (SUCCEEDED(m_device->CreateDepthStencilView(tex, nullptr, &dsv)) && dsv) {
            m_depthStencilTexture = tex;
            m_depthStencilView = dsv;
            m_dsvWidth = width;
            m_dsvHeight = height;
            m_dsvSampleCount = sampleDesc.Count;
            m_dsvSampleQuality = sampleDesc.Quality;
            return true;
        }
        SafeRelease(tex);
    }

    return false;
}

void Hitbox3DFillRenderer::BeginFrame() {
    m_hasFrameView = false;
    m_nonCritical.clear();
    m_critical.clear();
}

bool Hitbox3DFillRenderer::Submit(const OW::Matrix& view,
                                  const OW::Vector2& sourceSize,
                                  const OW::Vector2& fillOffset,
                                  const Instance& instance,
                                  bool isCritical) {
    if (!m_ready || !IsFiniteInstance(instance))
        return false;
    if (!std::isfinite(sourceSize.X) || !std::isfinite(sourceSize.Y) ||
        sourceSize.X <= 0.0f || sourceSize.Y <= 0.0f ||
        !std::isfinite(fillOffset.X) || !std::isfinite(fillOffset.Y)) {
        return false;
    }

    if (!m_hasFrameView) {
        m_frameConstants.viewRowX[0] = view.m11;
        m_frameConstants.viewRowX[1] = view.m21;
        m_frameConstants.viewRowX[2] = view.m31;
        m_frameConstants.viewRowX[3] = view.m41;

        m_frameConstants.viewRowY[0] = view.m12;
        m_frameConstants.viewRowY[1] = view.m22;
        m_frameConstants.viewRowY[2] = view.m32;
        m_frameConstants.viewRowY[3] = view.m42;

        m_frameConstants.viewRowW[0] = view.m14;
        m_frameConstants.viewRowW[1] = view.m24;
        m_frameConstants.viewRowW[2] = view.m34;
        m_frameConstants.viewRowW[3] = view.m44;

        m_frameConstants.params[0] = (fillOffset.X / sourceSize.X) * 2.0f;
        m_frameConstants.params[1] = -(fillOffset.Y / sourceSize.Y) * 2.0f;
        m_frameConstants.params[2] = kNearPlane;
        m_frameConstants.params[3] = 0.0f;

        if (!AllFinite(m_frameConstants.viewRowX, 4) ||
            !AllFinite(m_frameConstants.viewRowY, 4) ||
            !AllFinite(m_frameConstants.viewRowW, 4) ||
            !AllFinite(m_frameConstants.params, 4)) {
            return false;
        }
        m_hasFrameView = true;
    }

    if (isCritical)
        m_critical.push_back(instance);
    else
        m_nonCritical.push_back(instance);

    return true;
}

bool Hitbox3DFillRenderer::Flush(ID3D11RenderTargetView* targetRtv) {
    const size_t totalInstances = m_nonCritical.size() + m_critical.size();
    if (!m_ready || !m_context || !targetRtv || !m_hasFrameView || totalInstances == 0) {
        BeginFrame();
        return false;
    }

    ID3D11Resource* targetResource = nullptr;
    targetRtv->GetResource(&targetResource);
    if (!targetResource) {
        BeginFrame();
        return false;
    }

    ID3D11Texture2D* targetTexture = nullptr;
    const HRESULT qiHr = targetResource->QueryInterface(IID_PPV_ARGS(&targetTexture));
    SafeRelease(targetResource);
    if (FAILED(qiHr) || !targetTexture) {
        BeginFrame();
        return false;
    }

    D3D11_TEXTURE2D_DESC rtDesc{};
    targetTexture->GetDesc(&rtDesc);
    SafeRelease(targetTexture);

    if (!EnsureDepthStencil(rtDesc.Width, rtDesc.Height, rtDesc.SampleDesc) ||
        !EnsureInstanceBuffer(totalInstances)) {
        BeginFrame();
        return false;
    }

    // Order non-critical body shapes first and critical head shapes second so
    // exact depth ties at the intersection seam conservatively favor body.
    m_uploadScratch.clear();
    m_uploadScratch.reserve(totalInstances);
    m_uploadScratch.insert(m_uploadScratch.end(), m_nonCritical.begin(), m_nonCritical.end());
    m_uploadScratch.insert(m_uploadScratch.end(), m_critical.begin(), m_critical.end());

    {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(m_context->Map(m_instanceBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            BeginFrame();
            return false;
        }
        std::memcpy(mapped.pData, m_uploadScratch.data(), totalInstances * sizeof(Instance));
        m_context->Unmap(m_instanceBuffer, 0);
    }

    {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(m_context->Map(m_constantBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            BeginFrame();
            return false;
        }
        std::memcpy(mapped.pData, &m_frameConstants, sizeof(ViewConstantBuffer));
        m_context->Unmap(m_constantBuffer, 0);
    }

    const D3D11_VIEWPORT viewport{
        0.0f, 0.0f,
        static_cast<float>(rtDesc.Width), static_cast<float>(rtDesc.Height),
        0.0f, 1.0f
    };
    m_context->RSSetViewports(1, &viewport);
    m_context->RSSetState(m_rasterizerState);
    m_context->OMSetRenderTargets(1, &targetRtv, m_depthStencilView);
    // Reverse-Z clears depth to 0.0 (infinitely far) and stencil to 0 (unshaded).
    m_context->ClearDepthStencilView(
        m_depthStencilView, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);

    ID3D11Buffer* vertexBuffers[2] = {m_meshVertexBuffer, m_instanceBuffer};
    const UINT strides[2] = {sizeof(Vertex), sizeof(Instance)};
    const UINT offsets[2] = {0, 0};
    m_context->IASetInputLayout(m_inputLayout);
    m_context->IASetVertexBuffers(0, 2, vertexBuffers, strides, offsets);
    m_context->IASetIndexBuffer(m_meshIndexBuffer, DXGI_FORMAT_R16_UINT, 0);
    m_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    m_context->VSSetShader(m_vertexShader, nullptr, 0);
    m_context->VSSetConstantBuffers(0, 1, &m_constantBuffer);
    m_context->GSSetShader(nullptr, nullptr, 0);
    m_context->HSSetShader(nullptr, nullptr, 0);
    m_context->DSSetShader(nullptr, nullptr, 0);
    m_context->CSSetShader(nullptr, nullptr, 0);

    const float blendFactor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    const UINT instanceCount = static_cast<UINT>(totalInstances);

    // Pass 1: Depth-only prepass writes nearest 3D hitbox surface depth per pixel.
    m_context->PSSetShader(nullptr, nullptr, 0);
    m_context->OMSetBlendState(m_depthOnlyBlendState, blendFactor, 0xFFFFFFFF);
    m_context->OMSetDepthStencilState(m_depthPrepassState, 0);
    m_context->DrawIndexedInstanced(m_indexCount, instanceCount, 0, 0, 0);

    // Pass 2: Shade only nearest surfaces (depth == prepass) and guard with
    // stencil != 1 -> replace 1 so overlapping shapes never compound alpha.
    m_context->PSSetShader(m_pixelShader, nullptr, 0);
    m_context->OMSetBlendState(m_colorBlendState, blendFactor, 0xFFFFFFFF);
    m_context->OMSetDepthStencilState(m_colorPassState, 1);
    m_context->DrawIndexedInstanced(m_indexCount, instanceCount, 0, 0, 0);

    // Detach depth-stencil buffer before ImGui renders 2D overlay layers on top.
    m_context->OMSetRenderTargets(1, &targetRtv, nullptr);

    BeginFrame();
    return true;
}

Hitbox3DFillRenderer& HitboxFill3D() {
    static Hitbox3DFillRenderer instance;
    return instance;
}

} // namespace Render
