#include "Renderer/HitboxFillRenderer.hpp"
#include "Game/ModelShapes.hpp"

#include <d3d11.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

struct PixelRGBA {
    uint8_t r, g, b, a;
};

OW::Matrix MakePerspectiveMatrix(float aspect, float fovYRad) {
    // Matches OW::Matrix::WorldToScreen (src/Utils/Types.cpp):
    // screenX = m11*x + m21*y + m31*z + m41
    // screenY = m12*x + m22*y + m32*z + m42
    // screenW = m14*x + m24*y + m34*z + m44
    // Camera at origin looking toward +Z, +X right, +Y up.
    const float yScale = 1.0f / std::tan(fovYRad * 0.5f);
    const float xScale = yScale / aspect;
    OW::Matrix m{};
    m.m11 = xScale;
    m.m22 = yScale;
    m.m33 = 1.0f;
    m.m34 = 1.0f;
    return m;
}

bool ProjectPoint(const OW::Matrix& view, const OW::Vector3& world, int width, int height, int& px, int& py) {
    const float sx = view.m11 * world.X + view.m21 * world.Y + view.m31 * world.Z + view.m41;
    const float sy = view.m12 * world.X + view.m22 * world.Y + view.m32 * world.Z + view.m42;
    const float sw = view.m14 * world.X + view.m24 * world.Y + view.m34 * world.Z + view.m44;
    if (sw <= 0.05f)
        return false;
    const float ndcX = sx / sw;
    const float ndcY = sy / sw;
    px = static_cast<int>(std::floor((ndcX + 1.0f) * 0.5f * static_cast<float>(width)));
    py = static_cast<int>(std::floor((1.0f - ndcY) * 0.5f * static_cast<float>(height)));
    return px >= 0 && px < width && py >= 0 && py < height;
}

bool CreateOffscreenTarget(ID3D11Device* device, UINT width, UINT height,
                           ID3D11Texture2D** outTex,
                           ID3D11RenderTargetView** outRtv,
                           ID3D11Texture2D** outStaging) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, outTex)))
        return false;
    if (FAILED(device->CreateRenderTargetView(*outTex, nullptr, outRtv)))
        return false;

    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, outStaging)))
        return false;
    return true;
}

bool ReadBackPixels(ID3D11DeviceContext* context,
                    ID3D11Texture2D* rtTex,
                    ID3D11Texture2D* stagingTex,
                    UINT width, UINT height,
                    std::vector<PixelRGBA>& outPixels) {
    context->CopyResource(stagingTex, rtTex);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(stagingTex, 0, D3D11_MAP_READ, 0, &mapped)))
        return false;
    outPixels.resize(static_cast<size_t>(width) * height);
    const auto* src = static_cast<const uint8_t*>(mapped.pData);
    for (UINT y = 0; y < height; ++y) {
        std::memcpy(outPixels.data() + static_cast<size_t>(y) * width,
                    src + static_cast<size_t>(y) * mapped.RowPitch,
                    static_cast<size_t>(width) * sizeof(PixelRGBA));
    }
    context->Unmap(stagingTex, 0);
    return true;
}

bool ApproxPixel(const PixelRGBA& actual, int er, int eg, int eb, int ea, int tol = 2) {
    return std::abs(int(actual.r) - er) <= tol &&
           std::abs(int(actual.g) - eg) <= tol &&
           std::abs(int(actual.b) - eb) <= tol &&
           std::abs(int(actual.a) - ea) <= tol;
}

bool CreateTestDevice(ID3D11Device** device, ID3D11DeviceContext** context, bool& isHardware) {
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
    D3D_FEATURE_LEVEL achieved{};
    if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                    levels, 2, D3D11_SDK_VERSION, device, &achieved, context))) {
        isHardware = true;
        return true;
    }
    if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
                                    levels, 2, D3D11_SDK_VERSION, device, &achieved, context))) {
        isHardware = false;
        return true;
    }
    return false;
}

bool CheckPixelAt(const std::vector<PixelRGBA>& pixels, int width, int height,
                  const OW::Matrix& view, const OW::Vector3& worldPt,
                  const char* label, int er, int eg, int eb, int ea) {
    int px = 0, py = 0;
    if (!ProjectPoint(view, worldPt, width, height, px, py)) {
        std::fprintf(stderr, "FAIL [%s]: world point did not project inside screen\n", label);
        return false;
    }
    const PixelRGBA p = pixels[static_cast<size_t>(py) * width + px];
    if (!ApproxPixel(p, er, eg, eb, ea)) {
        std::fprintf(stderr,
                     "FAIL [%s] at (%d,%d): got RGBA(%u,%u,%u,%u), expected (%d,%d,%d,%d)\n",
                     label, px, py, p.r, p.g, p.b, p.a, er, eg, eb, ea);
        return false;
    }
    std::printf("PASS [%s] at (%d,%d): RGBA(%u,%u,%u,%u)\n", label, px, py, p.r, p.g, p.b, p.a);
    return true;
}

} // namespace

int main() {
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    bool isHardware = false;
    if (!CreateTestDevice(&device, &context, isHardware)) {
        std::fprintf(stderr, "FAIL: Could not create D3D11 device (hardware or WARP)\n");
        return 1;
    }
    std::printf("D3D11 test device: %s\n", isHardware ? "HARDWARE" : "WARP");

    Render::Hitbox3DFillRenderer renderer;
    if (!renderer.Initialize(device, context)) {
        std::fprintf(stderr, "FAIL: Hitbox3DFillRenderer::Initialize failed\n");
        return 1;
    }

    constexpr UINT kW = 640;
    constexpr UINT kH = 480;
    ID3D11Texture2D* rtTex = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11Texture2D* staging = nullptr;
    if (!CreateOffscreenTarget(device, kW, kH, &rtTex, &rtv, &staging)) {
        std::fprintf(stderr, "FAIL: CreateOffscreenTarget failed\n");
        return 1;
    }

    const OW::Matrix view = MakePerspectiveMatrix(float(kW) / float(kH), 1.2f);
    const OW::Vector2 sourceSize{static_cast<float>(kW), static_cast<float>(kH)};
    const OW::Vector2 zeroOffset{0.0f, 0.0f};
    const auto identityWorld = [](OW::Vector3 p) { return p; };
    std::vector<PixelRGBA> pixels;

    // ------------------------------------------------------------------
    // Test 1: Two overlapping semi-transparent yellow body capsules must
    // NOT compound alpha in their overlap region (transparent canvas).
    // ------------------------------------------------------------------
    {
        const float clearZero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        context->ClearRenderTargetView(rtv, clearZero);
        renderer.BeginFrame();

        OW::ModelShapes::Shape capLeft{};
        capLeft.a = {-0.7f, -0.3f, 4.0f};
        capLeft.b = {0.2f, 0.3f, 4.0f};
        capLeft.radius = 0.35f;

        OW::ModelShapes::Shape capRight{};
        capRight.a = {-0.2f, -0.3f, 4.25f};
        capRight.b = {0.7f, 0.3f, 4.25f};
        capRight.radius = 0.35f;

        const Render::Color yellowSemi(255, 255, 0, 64);
        Render::Hitbox3DFillRenderer::Instance instL{}, instR{};
        if (!Render::BuildHitbox3DInstance(capLeft, identityWorld, yellowSemi, instL) ||
            !Render::BuildHitbox3DInstance(capRight, identityWorld, yellowSemi, instR)) {
            std::fprintf(stderr, "FAIL [Test1]: BuildHitbox3DInstance failed\n");
            return 1;
        }
        renderer.Submit(view, sourceSize, zeroOffset, instL, false);
        renderer.Submit(view, sourceSize, zeroOffset, instR, false);
        if (!renderer.Flush(rtv)) {
            std::fprintf(stderr, "FAIL [Test1]: Flush returned false\n");
            return 1;
        }
        if (!ReadBackPixels(context, rtTex, staging, kW, kH, pixels))
            return 1;

        // With premultiplied blend on (0,0,0,0): RGB = 255*(64/255) = 64, A = 64.
        // If double-blended, A would become ~112 instead of 64.
        if (!CheckPixelAt(pixels, kW, kH, view, {-0.65f, -0.25f, 4.0f}, "Test1-LeftOnly", 64, 64, 0, 64))
            return 1;
        if (!CheckPixelAt(pixels, kW, kH, view, {0.65f, 0.25f, 4.25f}, "Test1-RightOnly", 64, 64, 0, 64))
            return 1;
        if (!CheckPixelAt(pixels, kW, kH, view, {0.0f, 0.0f, 4.0f}, "Test1-OverlapNoDarken", 64, 64, 0, 64))
            return 1;
        if (!CheckPixelAt(pixels, kW, kH, view, {0.0f, 1.8f, 4.0f}, "Test1-BackgroundEmpty", 0, 0, 0, 0))
            return 1;
    }

    // ------------------------------------------------------------------
    // Test 2: Head sphere partially buried inside torso/chest capsule.
    // Exposed upper head stays red; lower buried portion is occluded by
    // the nearer yellow torso capsule (no red leak, no orange blend).
    // ------------------------------------------------------------------
    {
        const float clearZero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        context->ClearRenderTargetView(rtv, clearZero);
        renderer.BeginFrame();

        OW::ModelShapes::Shape torso{};
        torso.a = {0.0f, -0.55f, 4.0f};
        torso.b = {0.0f, 0.10f, 4.0f};
        torso.radius = 0.42f; // Front surface reaches z = 3.58, top cap reaches y = 0.52 at center

        // Head sphere sits slightly behind torso front, bottom buried in torso cap
        OW::ModelShapes::Shape head{};
        head.a = {0.0f, 0.45f, 4.10f};
        head.b = head.a;
        head.radius = 0.28f; // y in [0.17, 0.73], front surface at z = 3.82

        const Render::Color bodyYellow(255, 255, 0, 128);
        const Render::Color headRed(255, 64, 32, 128);
        Render::Hitbox3DFillRenderer::Instance instTorso{}, instHead{};
        if (!Render::BuildHitbox3DInstance(torso, identityWorld, bodyYellow, instTorso) ||
            !Render::BuildHitbox3DInstance(head, identityWorld, headRed, instHead)) {
            std::fprintf(stderr, "FAIL [Test2]: BuildHitbox3DInstance failed\n");
            return 1;
        }
        // Submit head BEFORE torso to prove order independence (depth resolves occlusion).
        renderer.Submit(view, sourceSize, zeroOffset, instHead, true);
        renderer.Submit(view, sourceSize, zeroOffset, instTorso, false);
        if (!renderer.Flush(rtv)) {
            std::fprintf(stderr, "FAIL [Test2]: Flush returned false\n");
            return 1;
        }
        if (!ReadBackPixels(context, rtTex, staging, kW, kH, pixels))
            return 1;

        // Expected premultiplied colors:
        // bodyYellow (255,255,0,128) -> (128, 128, 0, 128)
        // headRed    (255,64,32,128) -> (128, 32, 16, 128)
        if (!CheckPixelAt(pixels, kW, kH, view, {0.0f, 0.60f, 4.10f}, "Test2-HeadExposedTop", 128, 32, 16, 128))
            return 1;
        if (!CheckPixelAt(pixels, kW, kH, view, {0.0f, 0.25f, 4.0f}, "Test2-HeadBuriedOccludedByBody", 128, 128, 0, 128))
            return 1;
        if (!CheckPixelAt(pixels, kW, kH, view, {0.0f, -0.35f, 4.0f}, "Test2-TorsoLower", 128, 128, 0, 128))
            return 1;
    }

    // ------------------------------------------------------------------
    // Test 3: Head in front of body (leaning forward) stays red and
    // occludes the yellow torso behind it without compounding alpha.
    // ------------------------------------------------------------------
    {
        const float clearZero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        context->ClearRenderTargetView(rtv, clearZero);
        renderer.BeginFrame();

        OW::ModelShapes::Shape torso{};
        torso.a = {0.0f, -0.4f, 4.5f};
        torso.b = {0.0f, 0.4f, 4.5f};
        torso.radius = 0.4f;

        OW::ModelShapes::Shape headFront{};
        headFront.a = {0.0f, 0.0f, 3.6f};
        headFront.b = headFront.a;
        headFront.radius = 0.22f;

        const Render::Color bodyYellow(255, 255, 0, 128);
        const Render::Color headRed(255, 64, 32, 128);
        Render::Hitbox3DFillRenderer::Instance instTorso{}, instHead{};
        Render::BuildHitbox3DInstance(torso, identityWorld, bodyYellow, instTorso);
        Render::BuildHitbox3DInstance(headFront, identityWorld, headRed, instHead);
        renderer.Submit(view, sourceSize, zeroOffset, instTorso, false);
        renderer.Submit(view, sourceSize, zeroOffset, instHead, true);
        renderer.Flush(rtv);
        if (!ReadBackPixels(context, rtTex, staging, kW, kH, pixels))
            return 1;

        if (!CheckPixelAt(pixels, kW, kH, view, {0.0f, 0.0f, 3.6f}, "Test3-HeadInFrontOfBody", 128, 32, 16, 128))
            return 1;
        if (!CheckPixelAt(pixels, kW, kH, view, {0.30f, 0.0f, 4.5f}, "Test3-BodyAroundHead", 128, 128, 0, 128))
            return 1;
    }

    // ------------------------------------------------------------------
    // Test 4: Opaque black (fuser) canvas overlap consistency.
    // ------------------------------------------------------------------
    {
        const float clearOpaque[4] = {1.0f / 255.0f, 1.0f / 255.0f, 1.0f / 255.0f, 1.0f};
        context->ClearRenderTargetView(rtv, clearOpaque);
        renderer.BeginFrame();

        OW::ModelShapes::Shape capA{};
        capA.a = {-0.5f, 0.0f, 4.0f};
        capA.b = {0.1f, 0.0f, 4.0f};
        capA.radius = 0.3f;
        OW::ModelShapes::Shape capB{};
        capB.a = {-0.1f, 0.0f, 4.2f};
        capB.b = {0.5f, 0.0f, 4.2f};
        capB.radius = 0.3f;

        const Render::Color yellowSemi(255, 255, 0, 64);
        Render::Hitbox3DFillRenderer::Instance instA{}, instB{};
        Render::BuildHitbox3DInstance(capA, identityWorld, yellowSemi, instA);
        Render::BuildHitbox3DInstance(capB, identityWorld, yellowSemi, instB);
        renderer.Submit(view, sourceSize, zeroOffset, instA, false);
        renderer.Submit(view, sourceSize, zeroOffset, instB, false);
        renderer.Flush(rtv);
        if (!ReadBackPixels(context, rtTex, staging, kW, kH, pixels))
            return 1;

        if (!CheckPixelAt(pixels, kW, kH, view, {-0.45f, 0.0f, 4.0f}, "Test4-OpaqueSingle", 65, 65, 1, 255))
            return 1;
        if (!CheckPixelAt(pixels, kW, kH, view, {0.0f, 0.0f, 4.0f}, "Test4-OpaqueOverlapSame", 65, 65, 1, 255))
            return 1;
    }

    // ------------------------------------------------------------------
    // Test 4B: Dynamic instance buffer geometric growth (>256 -> 512 -> 1024).
    // Verifies EnsureInstanceBuffer preserves prevCapacity across reallocations
    // and accurately renders instances past index 256 and index 512.
    // ------------------------------------------------------------------
    {
        const float clearZero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        const Render::Color offscreenYellow(255, 255, 0, 64);
        const Render::Color markerRed(255, 64, 32, 128);
        const auto runGrowthFrame = [&](size_t totalCount, const char* label) -> bool {
            context->ClearRenderTargetView(rtv, clearZero);
            renderer.BeginFrame();
            for (size_t i = 0; i + 1 < totalCount; ++i) {
                OW::ModelShapes::Shape bg{};
                const float x = -1.6f + 0.01f * static_cast<float>(i % 100);
                bg.a = {x, -1.2f, 8.0f};
                bg.b = {x, -1.0f, 8.0f};
                bg.radius = 0.05f;
                Render::Hitbox3DFillRenderer::Instance inst{};
                if (Render::BuildHitbox3DInstance(bg, identityWorld, offscreenYellow, inst))
                    renderer.Submit(view, sourceSize, zeroOffset, inst, false);
            }
            // Final instance sits past index 256 / 512 at center screen (0, 0, 4.0).
            OW::ModelShapes::Shape marker{};
            marker.a = {0.0f, 0.0f, 4.0f};
            marker.b = marker.a;
            marker.radius = 0.25f;
            Render::Hitbox3DFillRenderer::Instance instMarker{};
            if (!Render::BuildHitbox3DInstance(marker, identityWorld, markerRed, instMarker)) {
                std::fprintf(stderr, "FAIL [%s]: BuildHitbox3DInstance failed\n", label);
                return false;
            }
            renderer.Submit(view, sourceSize, zeroOffset, instMarker, true);
            if (!renderer.Flush(rtv)) {
                std::fprintf(stderr, "FAIL [%s]: Flush failed\n", label);
                return false;
            }
            if (!ReadBackPixels(context, rtTex, staging, kW, kH, pixels))
                return false;
            return CheckPixelAt(pixels, kW, kH, view, {0.0f, 0.0f, 4.0f}, label, 128, 32, 16, 128);
        };

        if (!runGrowthFrame(300u, "Test4B-Growth300"))
            return 1;
        if (!runGrowthFrame(600u, "Test4B-Growth600"))
            return 1;
    }

    rtv->Release();
    rtTex->Release();
    staging->Release();

    // ------------------------------------------------------------------
    // Test 5: Realistic 1920x1080 benchmark (12 heroes x 20 shapes = 240
    // capsules/spheres per frame) measuring CPU submit + GPU draw time.
    // ------------------------------------------------------------------
    {
        constexpr UINT kBenchW = 1920;
        constexpr UINT kBenchH = 1080;
        ID3D11Texture2D* benchTex = nullptr;
        ID3D11RenderTargetView* benchRtv = nullptr;
        ID3D11Texture2D* benchStaging = nullptr;
        if (!CreateOffscreenTarget(device, kBenchW, kBenchH, &benchTex, &benchRtv, &benchStaging))
            return 1;

        D3D11_QUERY_DESC qDisjointDesc{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        D3D11_QUERY_DESC qTimestampDesc{D3D11_QUERY_TIMESTAMP, 0};
        ID3D11Query* qDisjoint = nullptr;
        ID3D11Query* qStart = nullptr;
        ID3D11Query* qEnd = nullptr;
        device->CreateQuery(&qDisjointDesc, &qDisjoint);
        device->CreateQuery(&qTimestampDesc, &qStart);
        device->CreateQuery(&qTimestampDesc, &qEnd);

        const OW::Matrix benchView = MakePerspectiveMatrix(float(kBenchW) / float(kBenchH), 1.2f);
        const OW::Vector2 benchSrc{static_cast<float>(kBenchW), static_cast<float>(kBenchH)};

        struct BenchShape {
            OW::ModelShapes::Shape shape;
            Render::Color color;
            bool critical;
        };
        std::vector<BenchShape> scene;
        scene.reserve(12 * 20);
        for (int hero = 0; hero < 12; ++hero) {
            const float hx = -5.5f + float(hero) * 1.0f;
            const float hz = 8.0f + float(hero % 4) * 3.0f;
            for (int part = 0; part < 20; ++part) {
                BenchShape item{};
                const bool isHead = (part == 0);
                item.critical = isHead;
                item.color = isHead ? Render::Color(255, 64, 32, 64) : Render::Color(255, 255, 0, 64);
                const float py = isHead ? 1.55f : (0.15f + 0.065f * float(part));
                item.shape.a = {hx, py, hz};
                item.shape.b = isHead ? item.shape.a : OW::Vector3{hx + 0.1f, py + 0.25f, hz};
                item.shape.radius = isHead ? 0.16f : 0.18f;
                scene.push_back(item);
            }
        }

        const float clearZero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        // Warmup frames (also builds DSV + instance buffer).
        for (int w = 0; w < 10; ++w) {
            context->ClearRenderTargetView(benchRtv, clearZero);
            renderer.BeginFrame();
            for (const auto& item : scene) {
                Render::Hitbox3DFillRenderer::Instance inst{};
                if (Render::BuildHitbox3DInstance(item.shape, identityWorld, item.color, inst))
                    renderer.Submit(benchView, benchSrc, zeroOffset, inst, item.critical);
            }
            renderer.Flush(benchRtv);
        }
        context->Flush();

        constexpr int kFrames = 100;
        double cpuSubmitMsTotal = 0.0;
        double gpuDrawMsTotal = 0.0;
        int gpuValidSamples = 0;

        for (int f = 0; f < kFrames; ++f) {
            context->ClearRenderTargetView(benchRtv, clearZero);
            const auto t0 = std::chrono::steady_clock::now();
            renderer.BeginFrame();
            for (const auto& item : scene) {
                Render::Hitbox3DFillRenderer::Instance inst{};
                if (Render::BuildHitbox3DInstance(item.shape, identityWorld, item.color, inst))
                    renderer.Submit(benchView, benchSrc, zeroOffset, inst, item.critical);
            }
            const auto t1 = std::chrono::steady_clock::now();
            cpuSubmitMsTotal += std::chrono::duration<double, std::milli>(t1 - t0).count();

            if (qDisjoint && qStart && qEnd) {
                context->Begin(qDisjoint);
                context->End(qStart);
            }
            renderer.Flush(benchRtv);
            if (qDisjoint && qStart && qEnd) {
                context->End(qEnd);
                context->End(qDisjoint);
                D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjointData{};
                uint64_t tsStart = 0, tsEnd = 0;
                while (context->GetData(qDisjoint, &disjointData, sizeof(disjointData), 0) == S_FALSE) {}
                while (context->GetData(qStart, &tsStart, sizeof(tsStart), 0) == S_FALSE) {}
                while (context->GetData(qEnd, &tsEnd, sizeof(tsEnd), 0) == S_FALSE) {}
                if (!disjointData.Disjoint && disjointData.Frequency > 0 && tsEnd >= tsStart) {
                    gpuDrawMsTotal += (double(tsEnd - tsStart) / double(disjointData.Frequency)) * 1000.0;
                    ++gpuValidSamples;
                }
            }
        }

        std::printf("BENCH [1920x1080, 12 heroes x 20 shapes = 240 instances, %s]: "
                    "avg CPU submit = %.4f ms/frame, avg GPU 2-pass = %.4f ms/frame (%d samples)\n",
                    isHardware ? "HARDWARE" : "WARP",
                    cpuSubmitMsTotal / double(kFrames),
                    gpuValidSamples > 0 ? (gpuDrawMsTotal / double(gpuValidSamples)) : -1.0,
                    gpuValidSamples);

        if (qEnd) qEnd->Release();
        if (qStart) qStart->Release();
        if (qDisjoint) qDisjoint->Release();
        benchRtv->Release();
        benchTex->Release();
        benchStaging->Release();
    }

    renderer.Shutdown();
    context->Release();
    device->Release();
    std::printf("ALL V3HitboxFillSelfTest CHECKS PASSED\n");
    return 0;
}
