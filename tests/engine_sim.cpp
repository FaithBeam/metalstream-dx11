// End-to-end test for MetalStream DX11's sl.interposer.dll: replays the neXt-Ray engine's Streamline calls
// (NGXWrapper.cpp / device.cpp) against the DLL and checks the upscaled output and the D3D11 state.
//
//   wine engine_sim.exe [path\to\sl.interposer.dll]
#include <windows.h>
#include <d3d11.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "sl.h"
#include "sl_dlss.h"
#include "sl_pcl.h"
#include "sl_reflex.h"

namespace {

int g_failures = 0;
void Check(bool ok, const char* what)
{
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
    std::fflush(stdout);
    if (!ok)
        ++g_failures;
}

template <typename Fn>
Fn Proc(HMODULE m, const char* name)
{
    return reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(m, name)));
}

ID3D11Texture2D* MakeTexture(ID3D11Device* device, UINT w, UINT h, DXGI_FORMAT format, UINT bind, const void* data,
                             UINT pitch)
{
    D3D11_TEXTURE2D_DESC desc = {w, h, 1, 1, format, {1, 0}, D3D11_USAGE_DEFAULT, bind, 0, 0};
    D3D11_SUBRESOURCE_DATA init = {data, pitch, 0};
    ID3D11Texture2D* tex = nullptr;
    device->CreateTexture2D(&desc, data ? &init : nullptr, &tex);
    return tex;
}

std::vector<uint32_t> ReadBack(ID3D11Device* device, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex)
{
    D3D11_TEXTURE2D_DESC desc;
    tex->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    ID3D11Texture2D* staging = nullptr;
    std::vector<uint32_t> pixels;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &staging)))
        return pixels;
    ctx->CopyResource(staging, tex);
    D3D11_MAPPED_SUBRESOURCE mapped;
    if (SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped)))
    {
        pixels.resize(size_t(desc.Width) * desc.Height);
        for (UINT y = 0; y < desc.Height; ++y)
            std::memcpy(&pixels[size_t(y) * desc.Width],
                        static_cast<const uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch, desc.Width * 4);
        ctx->Unmap(staging, 0);
    }
    staging->Release();
    return pixels;
}

int Channel(uint32_t c, int shift) { return (c >> shift) & 0xFF; }

} // namespace

int main(int argc, char** argv)
{
    const char* dllPath = argc > 1 ? argv[1] : "sl.interposer.dll";

    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device,
                                   nullptr, &ctx);
    Check(SUCCEEDED(hr), "D3D11CreateDevice");
    if (FAILED(hr))
        return 1;

    HMODULE sl = LoadLibraryA(dllPath);
    Check(sl != nullptr, "LoadLibrary(sl.interposer.dll)");
    if (!sl)
        return 1;
    auto slInit_ = Proc<PFun_slInit*>(sl, "slInit");
    auto slSetD3DDevice_ = Proc<PFun_slSetD3DDevice*>(sl, "slSetD3DDevice");
    auto slIsFeatureSupported_ = Proc<PFun_slIsFeatureSupported*>(sl, "slIsFeatureSupported");
    auto slGetFeatureFunction_ = Proc<PFun_slGetFeatureFunction*>(sl, "slGetFeatureFunction");
    auto slGetNewFrameToken_ = Proc<PFun_slGetNewFrameToken*>(sl, "slGetNewFrameToken");
    auto slSetConstants_ = Proc<PFun_slSetConstants*>(sl, "slSetConstants");
    auto slSetTagForFrame_ = Proc<PFun_slSetTagForFrame*>(sl, "slSetTagForFrame");
    auto slEvaluateFeature_ = Proc<PFun_slEvaluateFeature*>(sl, "slEvaluateFeature");
    auto slShutdown_ = Proc<PFun_slShutdown*>(sl, "slShutdown");
    Check(slInit_ && slSetD3DDevice_ && slIsFeatureSupported_ && slGetFeatureFunction_ && slGetNewFrameToken_ &&
              slSetConstants_ && slSetTagForFrame_ && slEvaluateFeature_ && slShutdown_,
          "the 9 Streamline exports the engine imports");

    // SLWrapper::SL_Init
    sl::Preferences pref{};
    pref.applicationId = 231313132;
    pref.renderAPI = sl::RenderAPI::eD3D11;
    sl::Feature features[] = {sl::kFeatureReflex, sl::kFeaturePCL, sl::kFeatureDLSS};
    pref.featuresToLoad = features;
    pref.numFeaturesToLoad = 3;
    pref.flags = sl::PreferenceFlags::eUseFrameBasedResourceTagging;
    Check(slInit_(pref, sl::kSDKVersion) == sl::Result::eOk, "slInit");
    Check(slSetD3DDevice_(device) == sl::Result::eOk, "slSetD3DDevice");

    // SL_Reflex_Init / SL_DLSS_Init
    sl::AdapterInfo adapter{};
    Check(slIsFeatureSupported_(sl::kFeatureReflex, adapter) != sl::Result::eOk, "Reflex reported unsupported");
    Check(slIsFeatureSupported_(sl::kFeatureDLSS, adapter) == sl::Result::eOk, "DLSS reported supported");

    void* fn = nullptr;
    Check(slGetFeatureFunction_(sl::kFeatureDLSS, "slDLSSSetOptions", fn) == sl::Result::eOk && fn,
          "slGetFeatureFunction(slDLSSSetOptions)");
    auto setOptions = reinterpret_cast<PFun_slDLSSSetOptions*>(fn);
    Check(slGetFeatureFunction_(sl::kFeatureDLSS, "slDLSSGetOptimalSettings", fn) == sl::Result::eOk && fn,
          "slGetFeatureFunction(slDLSSGetOptimalSettings)");
    auto getOptimal = reinterpret_cast<PFun_slDLSSGetOptimalSettings*>(fn);
    Check(slGetFeatureFunction_(sl::kFeatureReflex, "slReflexSleep", fn) == sl::Result::eOk && fn,
          "slGetFeatureFunction(slReflexSleep)");
    auto reflexSleep = reinterpret_cast<PFun_slReflexSleep*>(fn);
    Check(slGetFeatureFunction_(sl::kFeatureReflex, "slReflexGetState", fn) == sl::Result::eOk && fn,
          "slGetFeatureFunction(slReflexGetState)");
    auto reflexGetState = reinterpret_cast<PFun_slReflexGetState*>(fn);
    Check(slGetFeatureFunction_(sl::kFeaturePCL, "slPCLSetMarker", fn) == sl::Result::eOk && fn,
          "slGetFeatureFunction(slPCLSetMarker)");
    auto pclSetMarker = reinterpret_cast<PFun_slPCLSetMarker*>(fn);

    const UINT outW = 1280, outH = 720, renderW = 640, renderH = 360;
    sl::ViewportHandle viewport{0};
    sl::DLSSOptions options{};
    options.mode = sl::DLSSMode::eMaxPerformance;
    options.outputWidth = outW;
    options.outputHeight = outH;
    options.colorBuffersHDR = sl::Boolean::eFalse;
    options.useAutoExposure = sl::Boolean::eTrue;
    Check(setOptions && setOptions(viewport, options) == sl::Result::eOk, "slDLSSSetOptions (performance)");
    sl::DLSSOptimalSettings optimal{};
    Check(getOptimal && getOptimal(options, optimal) == sl::Result::eOk && optimal.optimalRenderWidth == renderW &&
              optimal.optimalRenderHeight == renderH,
          "slDLSSGetOptimalSettings: 640x360 for 1280x720 performance");
    sl::ReflexState reflexState{};
    Check(reflexGetState && reflexGetState(reflexState) == sl::Result::eOk && !reflexState.lowLatencyAvailable,
          "slReflexGetState: low latency unavailable");

    // Engine render targets: color in (render size, larger texture like rt_Generic_0 at full size), output
    // (rt_sceneAA), depth (rt_tempzb), motion vectors.
    std::vector<uint32_t> image(size_t(outW) * outH, 0xFF00FF00); // green outside the render rect
    for (UINT y = 0; y < renderH; ++y)
        for (UINT x = 0; x < renderW; ++x)
            image[size_t(y) * outW + x] = x < renderW / 2 ? 0xFF0000FF : 0xFFFF0000;
    std::vector<float> depthData(size_t(outW) * outH, 0.5f);
    std::vector<uint32_t> mvData(size_t(outW) * outH, 0);
    ID3D11Texture2D* colorIn = MakeTexture(device, outW, outH, DXGI_FORMAT_R8G8B8A8_UNORM,
                                           D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, image.data(), outW * 4);
    ID3D11Texture2D* colorOut =
        MakeTexture(device, outW, outH, DXGI_FORMAT_R8G8B8A8_UNORM,
                    D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS, nullptr, 0);
    ID3D11Texture2D* depth = MakeTexture(device, outW, outH, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE,
                                         depthData.data(), outW * 4);
    ID3D11Texture2D* mvec = MakeTexture(device, outW, outH, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_SHADER_RESOURCE,
                                        mvData.data(), outW * 4);
    Check(colorIn && colorOut && depth && mvec, "engine render targets");

    // Game state that must survive slEvaluateFeature.
    ID3D11RenderTargetView* rtv = nullptr;
    device->CreateRenderTargetView(colorIn, nullptr, &rtv);
    ID3D11ShaderResourceView* srv = nullptr;
    device->CreateShaderResourceView(depth, nullptr, &srv);
    D3D11_VIEWPORT vpState = {1, 2, 300, 200, 0.1f, 0.9f};

    bool stateKept = true;
    sl::Result evalResult = sl::Result::eOk;
    for (uint32_t frame = 0; frame < 6; ++frame)
    {
        // CRenderDevice::on_idle
        sl::FrameToken* token = nullptr;
        Check(slGetNewFrameToken_(token, nullptr) == sl::Result::eOk && token, frame == 0 ? "slGetNewFrameToken" : "");
        if (!token)
            break;
        if (reflexSleep)
            reflexSleep(*token);
        if (pclSetMarker)
            pclSetMarker(sl::PCLMarker::eRenderSubmitStart, *token);

        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->RSSetViewports(1, &vpState);
        ctx->PSSetShaderResources(3, 1, &srv);

        // SLWrapper::SL_DLSS_Evaluate
        sl::Constants consts{};
        consts.mvecScale = {-1, -1};
        consts.jitterOffset = {0.f, 0.f};
        consts.cameraNear = 0.2f;
        consts.cameraFar = 1000.f;
        consts.cameraFOV = 1.2f;
        consts.cameraMotionIncluded = sl::Boolean::eTrue;
        consts.cameraAspectRatio = float(renderW) / float(renderH);
        consts.motionVectorsInvalidValue = 1.175494e-38f;
        consts.depthInverted = sl::Boolean::eFalse;
        consts.motionVectors3D = sl::Boolean::eFalse;
        consts.reset = sl::Boolean::eFalse;
        Check(slSetConstants_(consts, *token, viewport) == sl::Result::eOk, frame == 0 ? "slSetConstants" : "");

        sl::Resource rIn = {sl::ResourceType::eTex2d, colorIn, 0};
        sl::Resource rOut = {sl::ResourceType::eTex2d, colorOut, 0};
        sl::Resource rDepth = {sl::ResourceType::eTex2d, depth, 0};
        sl::Resource rMvec = {sl::ResourceType::eTex2d, mvec, 0};
        sl::Extent renderExtent{0, 0, renderW, renderH};
        sl::Extent fullExtent{0, 0, outW, outH};
        sl::ResourceTag tags[] = {
            {&rIn, sl::kBufferTypeScalingInputColor, sl::ResourceLifecycle::eOnlyValidNow, &renderExtent},
            {&rOut, sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eValidUntilPresent, &fullExtent},
            {&rDepth, sl::kBufferTypeDepth, sl::ResourceLifecycle::eOnlyValidNow, &renderExtent},
            {&rMvec, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eOnlyValidNow, &renderExtent},
        };
        Check(slSetTagForFrame_(*token, viewport, tags, 4, reinterpret_cast<sl::CommandBuffer*>(ctx)) == sl::Result::eOk,
              frame == 0 ? "slSetTagForFrame" : "");
        const sl::BaseStructure* inputs[] = {&viewport};
        evalResult = slEvaluateFeature_(sl::kFeatureDLSS, *token, inputs, 1, reinterpret_cast<sl::CommandBuffer*>(ctx));

        ID3D11RenderTargetView* rtvAfter = nullptr;
        ctx->OMGetRenderTargets(1, &rtvAfter, nullptr);
        UINT count = 1;
        D3D11_VIEWPORT vpAfter = {};
        ctx->RSGetViewports(&count, &vpAfter);
        ID3D11ShaderResourceView* srvAfter = nullptr;
        ctx->PSGetShaderResources(3, 1, &srvAfter);
        stateKept = stateKept && rtvAfter == rtv && srvAfter == srv && count == 1 &&
                    std::memcmp(&vpAfter, &vpState, sizeof(vpAfter)) == 0;
        if (rtvAfter)
            rtvAfter->Release();
        if (srvAfter)
            srvAfter->Release();
        if (pclSetMarker)
            pclSetMarker(sl::PCLMarker::eRenderSubmitEnd, *token);
    }
    Check(evalResult == sl::Result::eOk, "slEvaluateFeature(DLSS)");
    Check(stateKept, "game render target, viewport and shader resource survive the DLSS evaluation");

    std::vector<uint32_t> out = ReadBack(device, ctx, colorOut);
    Check(!out.empty(), "read back rt_sceneAA");
    if (!out.empty())
    {
        const uint32_t left = out[size_t(360) * outW + 200], right = out[size_t(360) * outW + 1080];
        std::printf("output left %08X right %08X\n", left, right);
        Check(Channel(left, 0) > 150 && Channel(left, 8) < 100 && Channel(left, 16) < 100,
              "upscaled: left half red (only the 640x360 render rect is used)");
        Check(Channel(right, 16) > 150 && Channel(right, 0) < 100 && Channel(right, 8) < 100, "upscaled: right half blue");
    }

    // Quality change in the options menu (Update_DLSSOptions), then another frame: feature is recreated.
    options.mode = sl::DLSSMode::eMaxQuality;
    Check(setOptions(viewport, options) == sl::Result::eOk, "slDLSSSetOptions (quality)");

    Check(slShutdown_() == sl::Result::eOk, "slShutdown");
    std::printf("%s (%d failure%s)\n", g_failures ? "FAILED" : "ALL PASSED", g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
