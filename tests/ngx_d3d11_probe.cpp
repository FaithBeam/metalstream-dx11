// Feasibility probe: does D3DMetal's nvngx.dll (DLSS -> MetalFX) work on Direct3D 11?
// Creates a D3D11 device, initializes NGX through nvngx.dll, creates the DLSS feature and upscales a
// 640x360 red|blue test image to 1280x720, then checks the output.
//
//   D3DM_ENABLE_METALFX=1 D3DM_VENDOR_ID=0x10DE wine ngx_d3d11_probe.exe
#include <windows.h>
#include <d3d11.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "nvsdk_ngx.h"
#include "nvsdk_ngx_defs.h"
#include "nvsdk_ngx_params.h"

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

using PFN_Init = NVSDK_NGX_Result(NVSDK_CONV*)(unsigned long long, const wchar_t*, ID3D11Device*,
                                                const NVSDK_NGX_FeatureCommonInfo*, NVSDK_NGX_Version);
using PFN_GetCaps = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter**);
using PFN_Alloc = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter**);
using PFN_Create = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D11DeviceContext*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*,
                                                  NVSDK_NGX_Handle**);
using PFN_Eval = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D11DeviceContext*, const NVSDK_NGX_Handle*, NVSDK_NGX_Parameter*,
                                                PFN_NVSDK_NGX_ProgressCallback);
using PFN_OptimalCallback = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter*);

ID3D11Texture2D* MakeTexture(ID3D11Device* device, UINT w, UINT h, DXGI_FORMAT format, UINT bind,
                             const void* data, UINT pitch)
{
    D3D11_TEXTURE2D_DESC desc = {w, h, 1, 1, format, {1, 0}, D3D11_USAGE_DEFAULT, bind, 0, 0};
    D3D11_SUBRESOURCE_DATA init = {data, pitch, 0};
    ID3D11Texture2D* tex = nullptr;
    device->CreateTexture2D(&desc, data ? &init : nullptr, &tex);
    return tex;
}

std::vector<uint32_t> ReadBack(ID3D11Device* device, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex, UINT w, UINT h)
{
    D3D11_TEXTURE2D_DESC desc;
    tex->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* staging = nullptr;
    std::vector<uint32_t> pixels;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &staging)))
        return pixels;
    ctx->CopyResource(staging, tex);
    D3D11_MAPPED_SUBRESOURCE mapped;
    if (SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped)))
    {
        pixels.resize(size_t(w) * h);
        for (UINT y = 0; y < h; ++y)
            std::memcpy(&pixels[size_t(y) * w], static_cast<const uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch,
                        w * 4);
        ctx->Unmap(staging, 0);
    }
    staging->Release();
    return pixels;
}

int Channel(uint32_t c, int shift) { return (c >> shift) & 0xFF; }

} // namespace

int main()
{
    char env[32];
    std::printf("D3DM_ENABLE_METALFX=%s\n", GetEnvironmentVariableA("D3DM_ENABLE_METALFX", env, sizeof(env)) ? env : "(unset)");

    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device,
                                   nullptr, &ctx);
    Check(SUCCEEDED(hr), "D3D11CreateDevice");
    if (FAILED(hr))
        return 1;

    HMODULE ngx = LoadLibraryW(L"nvngx.dll");
    Check(ngx != nullptr, "LoadLibrary(nvngx.dll)");
    if (!ngx)
        return 1;
    auto init = Proc<PFN_Init>(ngx, "NVSDK_NGX_D3D11_Init");
    auto getCaps = Proc<PFN_GetCaps>(ngx, "NVSDK_NGX_D3D11_GetCapabilityParameters");
    auto alloc = Proc<PFN_Alloc>(ngx, "NVSDK_NGX_D3D11_AllocateParameters");
    auto create = Proc<PFN_Create>(ngx, "NVSDK_NGX_D3D11_CreateFeature");
    auto eval = Proc<PFN_Eval>(ngx, "NVSDK_NGX_D3D11_EvaluateFeature");
    Check(init && getCaps && alloc && create && eval, "nvngx.dll D3D11 entry points");

    NVSDK_NGX_Result res = init(0x2401, L".", device, nullptr, NVSDK_NGX_Version_API);
    std::printf("NVSDK_NGX_D3D11_Init -> 0x%08X\n", static_cast<unsigned>(res));
    Check(NVSDK_NGX_SUCCEED(res), "NVSDK_NGX_D3D11_Init");

    NVSDK_NGX_Parameter* caps = nullptr;
    res = getCaps(&caps);
    Check(NVSDK_NGX_SUCCEED(res) && caps, "GetCapabilityParameters");
    if (!caps)
        return 1;
    int available = -1;
    res = caps->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &available);
    std::printf("SuperSampling.Available = %d (0x%08X)\n", available, static_cast<unsigned>(res));
    Check(available == 1, "DLSS (SuperSampling) available");

    const UINT outW = 1280, outH = 720;
    UINT renderW = 640, renderH = 360;
    void* callback = nullptr;
    caps->Get(NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback, &callback);
    std::printf("optimal settings callback: %p\n", callback);
    if (callback)
    {
        caps->Set(NVSDK_NGX_Parameter_Width, outW);
        caps->Set(NVSDK_NGX_Parameter_Height, outH);
        caps->Set(NVSDK_NGX_Parameter_PerfQualityValue, static_cast<unsigned int>(NVSDK_NGX_PerfQuality_Value_MaxPerf));
        caps->Set(NVSDK_NGX_Parameter_RTXValue, 0);
        res = reinterpret_cast<PFN_OptimalCallback>(callback)(caps);
        unsigned int w = 0, h = 0;
        caps->Get(NVSDK_NGX_Parameter_OutWidth, &w);
        caps->Get(NVSDK_NGX_Parameter_OutHeight, &h);
        std::printf("optimal render size for 1280x720 performance: %ux%u (0x%08X)\n", w, h, static_cast<unsigned>(res));
    }

    std::vector<uint32_t> image(size_t(renderW) * renderH);
    for (UINT y = 0; y < renderH; ++y)
        for (UINT x = 0; x < renderW; ++x)
            image[size_t(y) * renderW + x] = x < renderW / 2 ? 0xFF0000FF : 0xFFFF0000;
    std::vector<float> depthData(size_t(renderW) * renderH, 0.5f);
    std::vector<uint32_t> mvData(size_t(renderW) * renderH, 0); // R16G16_FLOAT zeros

    ID3D11Texture2D* color = MakeTexture(device, renderW, renderH, DXGI_FORMAT_R8G8B8A8_UNORM,
                                         D3D11_BIND_SHADER_RESOURCE, image.data(), renderW * 4);
    ID3D11Texture2D* depth = MakeTexture(device, renderW, renderH, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE,
                                         depthData.data(), renderW * 4);
    ID3D11Texture2D* mvec = MakeTexture(device, renderW, renderH, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_SHADER_RESOURCE,
                                        mvData.data(), renderW * 4);
    ID3D11Texture2D* output = MakeTexture(device, outW, outH, DXGI_FORMAT_R8G8B8A8_UNORM,
                                          D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, nullptr, 0);
    Check(color && depth && mvec && output, "test textures");

    NVSDK_NGX_Parameter* params = nullptr;
    res = alloc(&params);
    Check(NVSDK_NGX_SUCCEED(res) && params, "AllocateParameters");
    if (!params)
        return 1;
    params->Set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
    params->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
    params->Set(NVSDK_NGX_Parameter_Width, renderW);
    params->Set(NVSDK_NGX_Parameter_Height, renderH);
    params->Set(NVSDK_NGX_Parameter_OutWidth, outW);
    params->Set(NVSDK_NGX_Parameter_OutHeight, outH);
    params->Set(NVSDK_NGX_Parameter_PerfQualityValue, static_cast<unsigned int>(NVSDK_NGX_PerfQuality_Value_MaxPerf));
    params->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags,
                static_cast<int>(NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure));
    params->Set(NVSDK_NGX_Parameter_FreeMemOnReleaseFeature, 1);

    NVSDK_NGX_Handle* handle = nullptr;
    res = create(ctx, NVSDK_NGX_Feature_SuperSampling, params, &handle);
    std::printf("CreateFeature(DLSS) -> 0x%08X handle %p\n", static_cast<unsigned>(res), static_cast<void*>(handle));
    Check(NVSDK_NGX_SUCCEED(res) && handle, "CreateFeature(DLSS)");
    if (!handle)
        return 1;

    for (int frame = 0; frame < 4; ++frame)
    {
        params->Set(NVSDK_NGX_Parameter_Color, static_cast<ID3D11Resource*>(color));
        params->Set(NVSDK_NGX_Parameter_Output, static_cast<ID3D11Resource*>(output));
        params->Set(NVSDK_NGX_Parameter_Depth, static_cast<ID3D11Resource*>(depth));
        params->Set(NVSDK_NGX_Parameter_MotionVectors, static_cast<ID3D11Resource*>(mvec));
        params->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, 0.0f);
        params->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, 0.0f);
        params->Set(NVSDK_NGX_Parameter_MV_Scale_X, 1.0f);
        params->Set(NVSDK_NGX_Parameter_MV_Scale_Y, 1.0f);
        params->Set(NVSDK_NGX_Parameter_Reset, frame == 0 ? 1 : 0);
        params->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, renderW);
        params->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, renderH);
        params->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, 1.0f);
        params->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, 1.0f);
        res = eval(ctx, handle, params, nullptr);
        if (frame == 0)
            std::printf("EvaluateFeature -> 0x%08X\n", static_cast<unsigned>(res));
    }
    Check(NVSDK_NGX_SUCCEED(res), "EvaluateFeature(DLSS)");
    ctx->Flush();

    std::vector<uint32_t> out = ReadBack(device, ctx, output, outW, outH);
    Check(!out.empty(), "read back output");
    if (!out.empty())
    {
        const uint32_t left = out[size_t(360) * outW + 200];
        const uint32_t right = out[size_t(360) * outW + 1080];
        std::printf("output left %08X right %08X\n", left, right);
        Check(Channel(left, 0) > 150 && Channel(left, 16) < 100, "left half is red");
        Check(Channel(right, 16) > 150 && Channel(right, 0) < 100, "right half is blue");
    }

    std::printf("%s (%d failure%s)\n", g_failures ? "FAILED" : "ALL PASSED", g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
