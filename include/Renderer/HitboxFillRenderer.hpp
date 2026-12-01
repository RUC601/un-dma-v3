#pragma once

#include <d3d11.h>
#include <algorithm>
#include <cstdint>
#include <vector>
#include "Game/ModelShapes.hpp"
#include "Renderer/Renderer.hpp"
#include "Utils/Types.hpp"

namespace Render {

// Hardware-accelerated 3D hitbox fill pass using Reverse-Z depth prepass plus
// stencil once-per-pixel guarding.
// - Eliminates alpha over-blending where capsules overlap on screen.
// - Occludes critical (head) regions buried inside or behind body capsules
//   in true 3D view depth.
class Hitbox3DFillRenderer {
public:
    struct Instance {
        float worldA[3]{};
        float worldB[3]{};
        float worldU[3]{};
        float worldAxis[3]{};
        float worldW[3]{};
        float color[4]{};
    };

    Hitbox3DFillRenderer() = default;
    ~Hitbox3DFillRenderer();

    Hitbox3DFillRenderer(const Hitbox3DFillRenderer&) = delete;
    Hitbox3DFillRenderer& operator=(const Hitbox3DFillRenderer&) = delete;

    bool Initialize(ID3D11Device* device, ID3D11DeviceContext* context);
    void Shutdown();
    bool IsReady() const { return m_ready; }

    void BeginFrame();

    bool Submit(const OW::Matrix& view,
                const OW::Vector2& sourceSize,
                const OW::Vector2& fillOffset,
                const Instance& instance,
                bool isCritical);

    bool Flush(ID3D11RenderTargetView* targetRtv);

    size_t PendingCount() const { return m_nonCritical.size() + m_critical.size(); }

    static bool IsFiniteInstance(const Instance& inst);

private:
    struct Vertex {
        float nx, ny, nz;
        float endWeight;
    };

    struct ViewConstantBuffer {
        float viewRowX[4];
        float viewRowY[4];
        float viewRowW[4];
        float params[4]; // ndcOffsetX, ndcOffsetY, nearPlane, 0
    };

    bool CreatePipelineObjects();
    bool CreateUnitCapsuleMesh();
    bool EnsureInstanceBuffer(size_t requiredInstances);
    bool EnsureDepthStencil(UINT width, UINT height, const DXGI_SAMPLE_DESC& sampleDesc);
    void ReleaseDepthStencil();

    ID3D11Device*               m_device = nullptr;
    ID3D11DeviceContext*        m_context = nullptr;
    ID3D11VertexShader*         m_vertexShader = nullptr;
    ID3D11PixelShader*          m_pixelShader = nullptr;
    ID3D11InputLayout*          m_inputLayout = nullptr;
    ID3D11Buffer*               m_constantBuffer = nullptr;
    ID3D11Buffer*               m_meshVertexBuffer = nullptr;
    ID3D11Buffer*               m_meshIndexBuffer = nullptr;
    ID3D11Buffer*               m_instanceBuffer = nullptr;
    ID3D11RasterizerState*      m_rasterizerState = nullptr;
    ID3D11BlendState*           m_depthOnlyBlendState = nullptr;
    ID3D11BlendState*           m_colorBlendState = nullptr;
    ID3D11DepthStencilState*    m_depthPrepassState = nullptr;
    ID3D11DepthStencilState*    m_colorPassState = nullptr;

    ID3D11Texture2D*            m_depthStencilTexture = nullptr;
    ID3D11DepthStencilView*     m_depthStencilView = nullptr;
    UINT                        m_dsvWidth = 0;
    UINT                        m_dsvHeight = 0;
    UINT                        m_dsvSampleCount = 0;
    UINT                        m_dsvSampleQuality = 0;

    UINT                        m_indexCount = 0;
    size_t                      m_instanceCapacity = 0;
    bool                        m_ready = false;

    bool                        m_hasFrameView = false;
    ViewConstantBuffer          m_frameConstants{};
    std::vector<Instance>       m_nonCritical;
    std::vector<Instance>       m_critical;
    std::vector<Instance>       m_uploadScratch;
};

Hitbox3DFillRenderer& HitboxFill3D();

template <class World>
bool BuildHitbox3DInstance(const OW::ModelShapes::Shape& shape,
                           World&& world,
                           const Color& color,
                           Hitbox3DFillRenderer::Instance& out) {
    if (color.A <= 0 || !std::isfinite(shape.radius) || shape.radius <= 0.0f)
        return false;

    const OW::Vector3 d = shape.b - shape.a;
    const float length = d.Size();
    if (!std::isfinite(length))
        return false;

    const bool sphere = length < 1.e-6f;
    const OW::Vector3 axis = sphere ? OW::Vector3(0.0f, 1.0f, 0.0f) : d * (1.0f / length);
    OW::Vector3 u = OW::ModelShapes::Cross(
        axis, std::fabs(axis.Y) < 0.9f ? OW::Vector3(0.0f, 1.0f, 0.0f) : OW::Vector3(1.0f, 0.0f, 0.0f));
    const float uLen = u.Size();
    if (!std::isfinite(uLen) || uLen <= 1.e-6f)
        return false;
    u = u * (1.0f / uLen);
    const OW::Vector3 w = OW::ModelShapes::Cross(axis, u);

    const OW::Vector3 worldA = world(shape.a);
    const OW::Vector3 worldB = sphere ? worldA : world(shape.b);
    const OW::Vector3 worldU = world(shape.a + u * shape.radius) - worldA;
    const OW::Vector3 worldAxis = world(shape.a + axis * shape.radius) - worldA;
    const OW::Vector3 worldW = world(shape.a + w * shape.radius) - worldA;

    out.worldA[0] = worldA.X; out.worldA[1] = worldA.Y; out.worldA[2] = worldA.Z;
    out.worldB[0] = worldB.X; out.worldB[1] = worldB.Y; out.worldB[2] = worldB.Z;
    out.worldU[0] = worldU.X; out.worldU[1] = worldU.Y; out.worldU[2] = worldU.Z;
    out.worldAxis[0] = worldAxis.X; out.worldAxis[1] = worldAxis.Y; out.worldAxis[2] = worldAxis.Z;
    out.worldW[0] = worldW.X; out.worldW[1] = worldW.Y; out.worldW[2] = worldW.Z;
    out.color[0] = std::clamp(color.R / 255.0f, 0.0f, 1.0f);
    out.color[1] = std::clamp(color.G / 255.0f, 0.0f, 1.0f);
    out.color[2] = std::clamp(color.B / 255.0f, 0.0f, 1.0f);
    out.color[3] = std::clamp(color.A / 255.0f, 0.0f, 1.0f);

    return Hitbox3DFillRenderer::IsFiniteInstance(out);
}

} // namespace Render
