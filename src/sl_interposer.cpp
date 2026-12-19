// MetalStream DX11: a stand-in for NVIDIA Streamline's sl.interposer.dll for Direct3D 11 games on macOS.
//
// Streamline refuses DLSS under D3DMetal (it wants a real NVIDIA driver), but D3DMetal's own nvngx.dll
// implements the NGX D3D11 API on top of Apple's MetalFX. This DLL exports the Streamline entry points a
// D3D11 game uses and drives that nvngx.dll directly, with the same parameter mapping as Streamline's
// sl.dlss plugin. Reflex and PCL are reported as unavailable (their calls succeed and do nothing).
//
// Written for the neXt-Ray engine (STALKER Anomaly, Streamline 2.11.1, D3D11), which uses slInit,
// slSetD3DDevice, slIsFeatureSupported, slGetFeatureFunction (DLSS options, Reflex, PCL),
// slGetNewFrameToken, slSetConstants, slSetTagForFrame, slEvaluateFeature and slShutdown.
#include <windows.h>
#include <d3d11.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#define SL_INTERPOSER
#include "sl.h"
#include "sl_dlss.h"
#include "sl_pcl.h"
#include "sl_reflex.h"

#include "nvsdk_ngx.h"
#include "nvsdk_ngx_defs.h"
#include "nvsdk_ngx_params.h"

#ifndef METALSTREAM_DX11_VERSION
#define METALSTREAM_DX11_VERSION "dev"
#endif

namespace {

// ---------------------------------------------------------------------------------------------
// Logging: appdata\logs\metalstream_dx11.log next to the game's bin folder, else next to this DLL.
// ---------------------------------------------------------------------------------------------

std::mutex g_logMutex;
FILE* g_log = nullptr;
HMODULE g_self = nullptr;

void OpenLog()
{
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(g_self, path, MAX_PATH);
    std::wstring dir(path);
    dir = dir.substr(0, dir.find_last_of(L"\\/") + 1);
    const std::wstring candidates[] = {dir + L"..\\appdata\\logs\\metalstream_dx11.log", dir + L"metalstream_dx11.log"};
    for (const std::wstring& candidate : candidates)
    {
        g_log = _wfopen(candidate.c_str(), L"w");
        if (g_log)
            break;
    }
}

void Log(const char* fmt, ...)
{
    std::lock_guard<std::mutex> lock(g_logMutex);
    char line[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);
    if (!g_log)
        OpenLog();
    SYSTEMTIME t;
    GetLocalTime(&t);
    if (g_log)
    {
        std::fprintf(g_log, "[%02u:%02u:%02u.%03u] %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, line);
        std::fflush(g_log);
    }
    char debugLine[1100];
    snprintf(debugLine, sizeof(debugLine), "[metalstream_dx11] %s\n", line);
    OutputDebugStringA(debugLine);
}

// ---------------------------------------------------------------------------------------------
// NGX (D3DMetal's nvngx.dll)
// ---------------------------------------------------------------------------------------------

using PFN_Init = NVSDK_NGX_Result(NVSDK_CONV*)(unsigned long long, const wchar_t*, ID3D11Device*,
                                                const NVSDK_NGX_FeatureCommonInfo*, NVSDK_NGX_Version);
using PFN_Shutdown = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D11Device*);
using PFN_ParamsOut = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter**);
using PFN_DestroyParams = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter*);
using PFN_Create = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D11DeviceContext*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*,
                                                  NVSDK_NGX_Handle**);
using PFN_Release = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Handle*);
using PFN_Eval = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D11DeviceContext*, const NVSDK_NGX_Handle*, NVSDK_NGX_Parameter*,
                                                PFN_NVSDK_NGX_ProgressCallback);
using PFN_OptimalCallback = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter*);

struct Ngx
{
    HMODULE module = nullptr;
    PFN_Init init = nullptr;
    PFN_Shutdown shutdown = nullptr;
    PFN_ParamsOut getCaps = nullptr;
    PFN_ParamsOut allocParams = nullptr;
    PFN_DestroyParams destroyParams = nullptr;
    PFN_Create create = nullptr;
    PFN_Release release = nullptr;
    PFN_Eval eval = nullptr;

    bool initialized = false;
    bool dlssAvailable = false;
    NVSDK_NGX_Parameter* caps = nullptr;
};

template <typename Fn>
Fn Proc(HMODULE m, const char* name)
{
    return reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(m, name)));
}

// One DLSS feature per viewport (the engine uses viewport 0 only).
struct Viewport
{
    uint32_t id = UINT_MAX;
    bool hasOptions = false;
    sl::DLSSOptions options;
    bool hasConstants = false;
    sl::Constants consts;

    ID3D11Resource* colorIn = nullptr;
    ID3D11Resource* colorOut = nullptr;
    ID3D11Resource* depth = nullptr;
    ID3D11Resource* mvec = nullptr;
    ID3D11Resource* exposure = nullptr;
    sl::Extent colorInExt, colorOutExt, depthExt, mvecExt;

    NVSDK_NGX_Handle* handle = nullptr;
    NVSDK_NGX_Parameter* params = nullptr;
    uint32_t createdRenderW = 0, createdRenderH = 0, createdOutW = 0, createdOutH = 0;
    int createdFlags = 0;
    sl::DLSSMode createdMode = sl::DLSSMode::eOff;
    uint32_t createdPresetHash = 0;
    bool loggedEvalFailure = false;
    uint64_t evaluations = 0;
};

constexpr int kMaxViewports = 4;

std::mutex g_mutex;
Ngx g_ngx;
ID3D11Device* g_device = nullptr;
bool g_slInitialized = false;
uint64_t g_appId = 0;
Viewport g_viewports[kMaxViewports];
UINT g_statsMessage = 0;

struct Token : sl::FrameToken
{
    uint32_t index = 0;
    operator uint32_t() const override { return index; }
};
Token g_tokens[4];
uint32_t g_frameCounter = 0;

void SetResource(ID3D11Resource*& slot, void* native)
{
    ID3D11Resource* resource = static_cast<ID3D11Resource*>(native);
    if (slot == resource)
        return;
    if (resource)
        resource->AddRef();
    if (slot)
        slot->Release();
    slot = resource;
}

Viewport* FindViewport(uint32_t id, bool create)
{
    for (Viewport& vp : g_viewports)
        if (vp.id == id)
            return &vp;
    if (!create)
        return nullptr;
    for (Viewport& vp : g_viewports)
        if (vp.id == UINT_MAX)
        {
            vp.id = id;
            return &vp;
        }
    return nullptr;
}

void ReleaseFeature(Viewport& vp)
{
    if (vp.handle && g_ngx.release)
        g_ngx.release(vp.handle);
    vp.handle = nullptr;
    if (vp.params && g_ngx.destroyParams)
        g_ngx.destroyParams(vp.params);
    vp.params = nullptr;
}

void ResetViewport(Viewport& vp)
{
    ReleaseFeature(vp);
    for (ID3D11Resource** slot : {&vp.colorIn, &vp.colorOut, &vp.depth, &vp.mvec, &vp.exposure})
        SetResource(*slot, nullptr);
    vp = Viewport{};
}

bool LoadNgx()
{
    if (g_ngx.module)
        return true;
    g_ngx.module = LoadLibraryW(L"nvngx.dll");
    if (!g_ngx.module)
        g_ngx.module = LoadLibraryW(L"nvngx-on-metalfx.dll");
    if (!g_ngx.module)
    {
        Log("Could not load nvngx.dll (D3DMetal's DLSS -> MetalFX layer). Copy it and nvapi64.dll from "
            "D3DMetal's wine/x86_64-windows folder into the prefix's windows\\system32.");
        return false;
    }
    g_ngx.init = Proc<PFN_Init>(g_ngx.module, "NVSDK_NGX_D3D11_Init");
    g_ngx.shutdown = Proc<PFN_Shutdown>(g_ngx.module, "NVSDK_NGX_D3D11_Shutdown1");
    g_ngx.getCaps = Proc<PFN_ParamsOut>(g_ngx.module, "NVSDK_NGX_D3D11_GetCapabilityParameters");
    g_ngx.allocParams = Proc<PFN_ParamsOut>(g_ngx.module, "NVSDK_NGX_D3D11_AllocateParameters");
    g_ngx.destroyParams = Proc<PFN_DestroyParams>(g_ngx.module, "NVSDK_NGX_D3D11_DestroyParameters");
    g_ngx.create = Proc<PFN_Create>(g_ngx.module, "NVSDK_NGX_D3D11_CreateFeature");
    g_ngx.release = Proc<PFN_Release>(g_ngx.module, "NVSDK_NGX_D3D11_ReleaseFeature");
    g_ngx.eval = Proc<PFN_Eval>(g_ngx.module, "NVSDK_NGX_D3D11_EvaluateFeature");
    if (!g_ngx.init || !g_ngx.getCaps || !g_ngx.allocParams || !g_ngx.create || !g_ngx.eval)
    {
        Log("nvngx.dll lacks the NGX D3D11 entry points.");
        FreeLibrary(g_ngx.module);
        g_ngx = Ngx{};
        return false;
    }
    return true;
}

// Initializes NGX on the game's device (once).
bool EnsureNgx()
{
    if (g_ngx.initialized)
        return g_ngx.dlssAvailable;
    if (!g_device || !LoadNgx())
        return false;
    g_ngx.initialized = true;

    NVSDK_NGX_Result res = g_ngx.init(g_appId ? g_appId : 0x2401, L".", g_device, nullptr, NVSDK_NGX_Version_API);
    if (NVSDK_NGX_FAILED(res))
    {
        Log("NVSDK_NGX_D3D11_Init failed (0x%08X).", static_cast<unsigned>(res));
        return false;
    }
    res = g_ngx.getCaps(&g_ngx.caps);
    int available = 0;
    if (NVSDK_NGX_SUCCEED(res) && g_ngx.caps)
        g_ngx.caps->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &available);
    g_ngx.dlssAvailable = available == 1;
    Log("NGX D3D11 initialized; DLSS (MetalFX) %s.", g_ngx.dlssAvailable ? "available" : "NOT available");
    return g_ngx.dlssAvailable;
}

NVSDK_NGX_PerfQuality_Value PerfQuality(sl::DLSSMode mode)
{
    return static_cast<NVSDK_NGX_PerfQuality_Value>(static_cast<uint32_t>(mode) - 1);
}

const char* ModeName(sl::DLSSMode mode)
{
    switch (mode)
    {
    case sl::DLSSMode::eMaxPerformance: return "performance";
    case sl::DLSSMode::eBalanced: return "balanced";
    case sl::DLSSMode::eMaxQuality: return "quality";
    case sl::DLSSMode::eUltraPerformance: return "ultra performance";
    case sl::DLSSMode::eUltraQuality: return "ultra quality";
    case sl::DLSSMode::eDLAA: return "DLAA";
    default: return "off";
    }
}

uint32_t PresetHash(const sl::DLSSOptions& o)
{
    return static_cast<uint32_t>(o.dlaaPreset) ^ (static_cast<uint32_t>(o.qualityPreset) << 4) ^
           (static_cast<uint32_t>(o.balancedPreset) << 8) ^ (static_cast<uint32_t>(o.performancePreset) << 12) ^
           (static_cast<uint32_t>(o.ultraPerformancePreset) << 16) ^ (static_cast<uint32_t>(o.ultraQualityPreset) << 20);
}

sl::Extent FullExtent(ID3D11Resource* resource)
{
    sl::Extent ext;
    ID3D11Texture2D* tex = nullptr;
    if (resource && SUCCEEDED(resource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex))))
    {
        D3D11_TEXTURE2D_DESC desc;
        tex->GetDesc(&desc);
        ext.width = desc.Width;
        ext.height = desc.Height;
        tex->Release();
    }
    return ext;
}

void SetPresets(NVSDK_NGX_Parameter* p, const sl::DLSSOptions& o)
{
    p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, static_cast<unsigned int>(o.dlaaPreset));
    p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, static_cast<unsigned int>(o.qualityPreset));
    p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, static_cast<unsigned int>(o.balancedPreset));
    p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, static_cast<unsigned int>(o.performancePreset));
    p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance,
           static_cast<unsigned int>(o.ultraPerformancePreset));
    p->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality, static_cast<unsigned int>(o.ultraQualityPreset));
}

// Mirrors sl.dlss (dlssEntry.cpp, Streamline 2.11.1) for the D3D11 path.
sl::Result EvaluateDlss(Viewport& vp, ID3D11DeviceContext* ctx)
{
    if (!EnsureNgx())
        return sl::Result::eErrorFeatureNotSupported;
    if (!vp.hasOptions || vp.options.mode == sl::DLSSMode::eOff)
        return sl::Result::eErrorInvalidState;
    if (!vp.colorIn || !vp.colorOut || !vp.depth || !vp.mvec)
    {
        if (!vp.loggedEvalFailure)
            Log("DLSS evaluate: missing tagged input (color in %p, color out %p, depth %p, mvec %p).",
                static_cast<void*>(vp.colorIn), static_cast<void*>(vp.colorOut), static_cast<void*>(vp.depth),
                static_cast<void*>(vp.mvec));
        vp.loggedEvalFailure = true;
        return sl::Result::eErrorMissingInputParameter;
    }
    if (!ctx)
        return sl::Result::eErrorMissingInputParameter;

    sl::Extent colorInExt = vp.colorInExt ? vp.colorInExt : FullExtent(vp.colorIn);
    sl::Extent colorOutExt = vp.colorOutExt ? vp.colorOutExt : FullExtent(vp.colorOut);
    sl::Extent depthExt = vp.depthExt ? vp.depthExt : FullExtent(vp.depth);
    sl::Extent mvecExt = vp.mvecExt ? vp.mvecExt : FullExtent(vp.mvec);

    const sl::Constants& c = vp.consts;
    const sl::DLSSOptions& o = vp.options;
    const uint32_t renderW = colorInExt.width, renderH = colorInExt.height;
    const uint32_t outW = o.outputWidth != sl::INVALID_UINT && o.outputWidth ? o.outputWidth : colorOutExt.width;
    const uint32_t outH = o.outputHeight != sl::INVALID_UINT && o.outputHeight ? o.outputHeight : colorOutExt.height;

    int flags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
    if (o.colorBuffersHDR == sl::Boolean::eTrue)
        flags |= NVSDK_NGX_DLSS_Feature_Flags_IsHDR;
    if (c.depthInverted == sl::Boolean::eTrue)
        flags |= NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
    if (c.motionVectorsJittered == sl::Boolean::eTrue)
        flags |= NVSDK_NGX_DLSS_Feature_Flags_MVJittered;
    if (o.alphaUpscalingEnabled == sl::Boolean::eTrue)
        flags |= NVSDK_NGX_DLSS_Feature_Flags_AlphaUpscaling;
    if (o.useAutoExposure == sl::Boolean::eTrue || !vp.exposure)
        flags |= NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
    if (mvecExt.width > colorInExt.width || mvecExt.height > colorInExt.height)
        flags &= ~NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;

    bool reset = c.reset == sl::Boolean::eTrue;
    const uint32_t presets = PresetHash(o);
    if (!vp.handle || renderW != vp.createdRenderW || renderH != vp.createdRenderH || outW != vp.createdOutW ||
        outH != vp.createdOutH || flags != vp.createdFlags || o.mode != vp.createdMode || presets != vp.createdPresetHash)
    {
        ReleaseFeature(vp);
        if (NVSDK_NGX_FAILED(g_ngx.allocParams(&vp.params)) || !vp.params)
        {
            Log("NVSDK_NGX_D3D11_AllocateParameters failed.");
            return sl::Result::eErrorNGXFailed;
        }
        NVSDK_NGX_Parameter* p = vp.params;
        p->Set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
        p->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
        p->Set(NVSDK_NGX_Parameter_Width, renderW);
        p->Set(NVSDK_NGX_Parameter_Height, renderH);
        p->Set(NVSDK_NGX_Parameter_OutWidth, outW);
        p->Set(NVSDK_NGX_Parameter_OutHeight, outH);
        p->Set(NVSDK_NGX_Parameter_PerfQualityValue, static_cast<unsigned int>(PerfQuality(o.mode)));
        p->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, flags);
        p->Set(NVSDK_NGX_Parameter_FreeMemOnReleaseFeature, 1);
        SetPresets(p, o);
        NVSDK_NGX_Result res = g_ngx.create(ctx, NVSDK_NGX_Feature_SuperSampling, p, &vp.handle);
        if (NVSDK_NGX_FAILED(res) || !vp.handle)
        {
            Log("DLSS CreateFeature %ux%u -> %ux%u (%s, flags 0x%X) failed: 0x%08X", renderW, renderH, outW, outH,
                ModeName(o.mode), flags, static_cast<unsigned>(res));
            ReleaseFeature(vp);
            return sl::Result::eErrorNGXFailed;
        }
        Log("DLSS (MetalFX) feature created: %ux%u -> %ux%u, %s, flags 0x%X%s", renderW, renderH, outW, outH,
            ModeName(o.mode), flags, o.colorBuffersHDR == sl::Boolean::eTrue ? " (HDR)" : "");
        vp.createdRenderW = renderW;
        vp.createdRenderH = renderH;
        vp.createdOutW = outW;
        vp.createdOutH = outH;
        vp.createdFlags = flags;
        vp.createdMode = o.mode;
        vp.createdPresetHash = presets;
        vp.loggedEvalFailure = false;
        reset = true;
    }

    NVSDK_NGX_Parameter* p = vp.params;
    p->Set(NVSDK_NGX_Parameter_Reset, reset ? 1 : 0);
    p->Set(NVSDK_NGX_Parameter_MV_Scale_X, c.mvecScale.x * static_cast<float>(renderW));
    p->Set(NVSDK_NGX_Parameter_MV_Scale_Y, c.mvecScale.y * static_cast<float>(renderH));
    p->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, c.jitterOffset.x);
    p->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, c.jitterOffset.y);
    p->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, o.preExposure);
    p->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, o.exposureScale);
    p->Set(NVSDK_NGX_Parameter_Sharpness, o.sharpness);
    p->Set(NVSDK_NGX_Parameter_Color, vp.colorIn);
    p->Set(NVSDK_NGX_Parameter_MotionVectors, vp.mvec);
    p->Set(NVSDK_NGX_Parameter_Output, vp.colorOut);
    p->Set(NVSDK_NGX_Parameter_Depth, vp.depth);
    p->Set(NVSDK_NGX_Parameter_ExposureTexture, vp.exposure);
    p->Set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, colorInExt.left);
    p->Set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y, colorInExt.top);
    p->Set(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X, depthExt.left);
    p->Set(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y, depthExt.top);
    p->Set(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X, mvecExt.left);
    p->Set(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y, mvecExt.top);
    p->Set(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X, colorOutExt.left);
    p->Set(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y, colorOutExt.top);
    p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, renderW);
    p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, renderH);
    p->Set(NVSDK_NGX_Parameter_DLSS_Indicator_Invert_X_Axis, o.indicatorInvertAxisX == sl::Boolean::eTrue ? 1 : 0);
    p->Set(NVSDK_NGX_Parameter_DLSS_Indicator_Invert_Y_Axis, o.indicatorInvertAxisY == sl::Boolean::eTrue ? 1 : 0);

    NVSDK_NGX_Result res = g_ngx.eval(ctx, vp.handle, p, nullptr);
    if (NVSDK_NGX_FAILED(res))
    {
        if (!vp.loggedEvalFailure)
            Log("DLSS EvaluateFeature failed: 0x%08X", static_cast<unsigned>(res));
        vp.loggedEvalFailure = true;
        return sl::Result::eErrorNGXFailed;
    }
    if (vp.evaluations++ == 0)
        Log("First DLSS (MetalFX) frame: %ux%u -> %ux%u, mvec scale (%.1f, %.1f).", renderW, renderH, outW, outH,
            c.mvecScale.x * renderW, c.mvecScale.y * renderH);
    return sl::Result::eOk;
}

// ---------------------------------------------------------------------------------------------
// Feature functions handed out by slGetFeatureFunction
// ---------------------------------------------------------------------------------------------

sl::Result DlssSetOptions(const sl::ViewportHandle& viewport, const sl::DLSSOptions& options)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    Viewport* vp = FindViewport(static_cast<uint32_t>(viewport), true);
    if (!vp)
        return sl::Result::eErrorInvalidParameter;
    const bool changed = !vp->hasOptions || vp->options.mode != options.mode ||
                         vp->options.outputWidth != options.outputWidth ||
                         vp->options.outputHeight != options.outputHeight;
    vp->options = options;
    vp->options.next = nullptr;
    vp->hasOptions = true;
    if (changed)
        Log("DLSS options (viewport %u): %s, output %ux%u, HDR %s, auto exposure %s.", vp->id, ModeName(options.mode),
            options.outputWidth, options.outputHeight, options.colorBuffersHDR == sl::Boolean::eTrue ? "on" : "off",
            options.useAutoExposure == sl::Boolean::eTrue ? "on" : "off");
    if (options.mode == sl::DLSSMode::eOff)
        ReleaseFeature(*vp);
    return EnsureNgx() ? sl::Result::eOk : sl::Result::eErrorFeatureNotSupported;
}

sl::Result DlssGetOptimalSettings(const sl::DLSSOptions& options, sl::DLSSOptimalSettings& settings)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    // Fallback: the standard DLSS scale factors.
    float scale = 1.0f;
    switch (options.mode)
    {
    case sl::DLSSMode::eMaxPerformance: scale = 0.5f; break;
    case sl::DLSSMode::eBalanced: scale = 0.58f; break;
    case sl::DLSSMode::eMaxQuality: scale = 0.667f; break;
    case sl::DLSSMode::eUltraPerformance: scale = 0.333f; break;
    case sl::DLSSMode::eUltraQuality: scale = 0.77f; break;
    default: break;
    }
    settings.optimalRenderWidth = static_cast<uint32_t>(options.outputWidth * scale);
    settings.optimalRenderHeight = static_cast<uint32_t>(options.outputHeight * scale);
    settings.optimalSharpness = 0.0f;
    settings.renderWidthMin = settings.renderWidthMax = settings.optimalRenderWidth;
    settings.renderHeightMin = settings.renderHeightMax = settings.optimalRenderHeight;

    void* callback = nullptr;
    if (EnsureNgx() && g_ngx.caps &&
        NVSDK_NGX_SUCCEED(g_ngx.caps->Get(NVSDK_NGX_Parameter_DLSSOptimalSettingsCallback, &callback)) && callback)
    {
        g_ngx.caps->Set(NVSDK_NGX_Parameter_Width, options.outputWidth);
        g_ngx.caps->Set(NVSDK_NGX_Parameter_Height, options.outputHeight);
        g_ngx.caps->Set(NVSDK_NGX_Parameter_PerfQualityValue, static_cast<unsigned int>(PerfQuality(options.mode)));
        g_ngx.caps->Set(NVSDK_NGX_Parameter_RTXValue, 0);
        if (NVSDK_NGX_SUCCEED(reinterpret_cast<PFN_OptimalCallback>(callback)(g_ngx.caps)))
        {
            unsigned int w = 0, h = 0;
            g_ngx.caps->Get(NVSDK_NGX_Parameter_OutWidth, &w);
            g_ngx.caps->Get(NVSDK_NGX_Parameter_OutHeight, &h);
            if (w && h)
            {
                settings.optimalRenderWidth = settings.renderWidthMin = settings.renderWidthMax = w;
                settings.optimalRenderHeight = settings.renderHeightMin = settings.renderHeightMax = h;
            }
        }
    }
    return sl::Result::eOk;
}

sl::Result DlssGetState(const sl::ViewportHandle&, sl::DLSSState& state)
{
    state.estimatedVRAMUsageInBytes = 0;
    return sl::Result::eOk;
}

sl::Result ReflexGetState(sl::ReflexState& state)
{
    state.lowLatencyAvailable = false;
    state.latencyReportAvailable = false;
    state.statsWindowMessage = g_statsMessage; // registered, never posted
    state.flashIndicatorDriverControlled = false;
    return sl::Result::eOk;
}

sl::Result ReflexSleep(const sl::FrameToken&) { return sl::Result::eOk; }
sl::Result ReflexSetOptions(const sl::ReflexOptions&) { return sl::Result::eOk; }
sl::Result PclSetMarker(sl::PCLMarker, const sl::FrameToken&) { return sl::Result::eOk; }
sl::Result PclSetOptions(const sl::PCLOptions&) { return sl::Result::eOk; }
sl::Result PclGetState(sl::PCLState& state)
{
    state.statsWindowMessage = g_statsMessage;
    return sl::Result::eOk;
}

struct FeatureFunction
{
    sl::Feature feature;
    const char* name;
    void* fn;
};

const FeatureFunction kFeatureFunctions[] = {
    {sl::kFeatureDLSS, "slDLSSSetOptions", reinterpret_cast<void*>(&DlssSetOptions)},
    {sl::kFeatureDLSS, "slDLSSGetOptimalSettings", reinterpret_cast<void*>(&DlssGetOptimalSettings)},
    {sl::kFeatureDLSS, "slDLSSGetState", reinterpret_cast<void*>(&DlssGetState)},
    {sl::kFeatureReflex, "slReflexGetState", reinterpret_cast<void*>(&ReflexGetState)},
    {sl::kFeatureReflex, "slReflexSleep", reinterpret_cast<void*>(&ReflexSleep)},
    {sl::kFeatureReflex, "slReflexSetOptions", reinterpret_cast<void*>(&ReflexSetOptions)},
    {sl::kFeaturePCL, "slPCLSetMarker", reinterpret_cast<void*>(&PclSetMarker)},
    {sl::kFeaturePCL, "slPCLSetOptions", reinterpret_cast<void*>(&PclSetOptions)},
    {sl::kFeaturePCL, "slPCLGetState", reinterpret_cast<void*>(&PclGetState)},
};

bool IsViewport(const sl::BaseStructure* s)
{
    return s && std::memcmp(&s->structType, &sl::ViewportHandle::s_structType, sizeof(sl::StructType)) == 0;
}

} // namespace

// ---------------------------------------------------------------------------------------------
// Streamline core API
// ---------------------------------------------------------------------------------------------

sl::Result slInit(const sl::Preferences& pref, uint64_t sdkVersion)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_appId = pref.applicationId;
    g_slInitialized = true;
    if (!g_statsMessage)
        g_statsMessage = RegisterWindowMessageW(L"MetalStreamDX11_UnusedStatsMessage");
    Log("MetalStream DX11 %s: slInit (SDK 0x%016llX, app id %llu, render API %u).", METALSTREAM_DX11_VERSION,
        static_cast<unsigned long long>(sdkVersion), static_cast<unsigned long long>(pref.applicationId),
        static_cast<unsigned>(pref.renderAPI));
    return sl::Result::eOk;
}

sl::Result slShutdown()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    for (Viewport& vp : g_viewports)
        ResetViewport(vp);
    if (g_ngx.caps && g_ngx.destroyParams)
        g_ngx.destroyParams(g_ngx.caps);
    g_ngx.caps = nullptr;
    if (g_ngx.initialized && g_ngx.shutdown && g_device)
        g_ngx.shutdown(g_device);
    g_ngx.initialized = false;
    g_ngx.dlssAvailable = false;
    if (g_device)
        g_device->Release();
    g_device = nullptr;
    g_slInitialized = false;
    Log("slShutdown");
    return sl::Result::eOk;
}

sl::Result slSetD3DDevice(void* d3dDevice)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    ID3D11Device* device = nullptr;
    if (!d3dDevice || FAILED(static_cast<IUnknown*>(d3dDevice)->QueryInterface(__uuidof(ID3D11Device),
                                                                               reinterpret_cast<void**>(&device))))
    {
        Log("slSetD3DDevice: not a Direct3D 11 device; only D3D11 is supported.");
        return sl::Result::eErrorUnsupportedInterface;
    }
    if (g_device != device)
    {
        for (Viewport& vp : g_viewports)
            ReleaseFeature(vp);
        if (g_device)
            g_device->Release();
        g_device = device;
        g_ngx.initialized = false;
        g_ngx.dlssAvailable = false;
    }
    else
    {
        device->Release();
    }
    Log("slSetD3DDevice: D3D11 device %p.", static_cast<void*>(g_device));
    return sl::Result::eOk;
}

sl::Result slIsFeatureSupported(sl::Feature feature, const sl::AdapterInfo&)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (feature == sl::kFeatureDLSS)
    {
        const bool ok = EnsureNgx();
        Log("slIsFeatureSupported(DLSS) -> %s", ok ? "yes (MetalFX)" : "no");
        return ok ? sl::Result::eOk : sl::Result::eErrorFeatureNotSupported;
    }
    Log("slIsFeatureSupported(feature %u) -> no (only DLSS is provided)", feature);
    return sl::Result::eErrorFeatureNotSupported;
}

sl::Result slIsFeatureLoaded(sl::Feature feature, bool& loaded)
{
    loaded = feature == sl::kFeatureDLSS || feature == sl::kFeatureReflex || feature == sl::kFeaturePCL;
    return sl::Result::eOk;
}

sl::Result slSetFeatureLoaded(sl::Feature, bool) { return sl::Result::eOk; }

sl::Result slGetFeatureFunction(sl::Feature feature, const char* functionName, void*& function)
{
    function = nullptr;
    if (!functionName)
        return sl::Result::eErrorMissingInputParameter;
    for (const FeatureFunction& f : kFeatureFunctions)
    {
        if (f.feature == feature && std::strcmp(f.name, functionName) == 0)
        {
            function = f.fn;
            return sl::Result::eOk;
        }
    }
    Log("slGetFeatureFunction(feature %u, %s): not provided", feature, functionName);
    return sl::Result::eErrorFeatureMissing;
}

sl::Result slGetNewFrameToken(sl::FrameToken*& token, const uint32_t* frameIndex)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    const uint32_t index = frameIndex ? *frameIndex : ++g_frameCounter;
    Token& t = g_tokens[index % 4];
    t.index = index;
    token = &t;
    return sl::Result::eOk;
}

sl::Result slSetConstants(const sl::Constants& values, const sl::FrameToken&, const sl::ViewportHandle& viewport)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    Viewport* vp = FindViewport(static_cast<uint32_t>(viewport), true);
    if (!vp)
        return sl::Result::eErrorInvalidParameter;
    vp->consts = values;
    vp->consts.next = nullptr;
    vp->hasConstants = true;
    return sl::Result::eOk;
}

static void ApplyTags(Viewport& vp, const sl::ResourceTag* tags, uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i)
    {
        const sl::ResourceTag& tag = tags[i];
        void* native = tag.resource ? tag.resource->native : nullptr;
        switch (tag.type)
        {
        case sl::kBufferTypeScalingInputColor: SetResource(vp.colorIn, native); vp.colorInExt = tag.extent; break;
        case sl::kBufferTypeScalingOutputColor: SetResource(vp.colorOut, native); vp.colorOutExt = tag.extent; break;
        case sl::kBufferTypeDepth: SetResource(vp.depth, native); vp.depthExt = tag.extent; break;
        case sl::kBufferTypeMotionVectors: SetResource(vp.mvec, native); vp.mvecExt = tag.extent; break;
        case sl::kBufferTypeExposure: SetResource(vp.exposure, native); break;
        default: break;
        }
    }
}

sl::Result slSetTagForFrame(const sl::FrameToken&, const sl::ViewportHandle& viewport, const sl::ResourceTag* resources,
                            uint32_t numResources, sl::CommandBuffer*)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    Viewport* vp = FindViewport(static_cast<uint32_t>(viewport), true);
    if (!vp)
        return sl::Result::eErrorInvalidParameter;
    ApplyTags(*vp, resources, numResources);
    return sl::Result::eOk;
}

sl::Result slSetTag(const sl::ViewportHandle& viewport, const sl::ResourceTag* tags, uint32_t numTags,
                    sl::CommandBuffer*)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    Viewport* vp = FindViewport(static_cast<uint32_t>(viewport), true);
    if (!vp)
        return sl::Result::eErrorInvalidParameter;
    ApplyTags(*vp, tags, numTags);
    return sl::Result::eOk;
}

sl::Result slEvaluateFeature(sl::Feature feature, const sl::FrameToken&, const sl::BaseStructure** inputs,
                             uint32_t numInputs, sl::CommandBuffer* cmdBuffer)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (feature != sl::kFeatureDLSS)
        return sl::Result::eErrorFeatureNotSupported;

    uint32_t viewportId = 0;
    for (uint32_t i = 0; i < numInputs; ++i)
    {
        for (const sl::BaseStructure* s = inputs[i]; s; s = s->next)
        {
            if (IsViewport(s))
            {
                viewportId = static_cast<uint32_t>(*static_cast<const sl::ViewportHandle*>(s));
                break;
            }
        }
    }
    Viewport* vp = FindViewport(viewportId, false);
    if (!vp)
        return sl::Result::eErrorInvalidParameter;
    return EvaluateDlss(*vp, reinterpret_cast<ID3D11DeviceContext*>(cmdBuffer));
}

sl::Result slGetFeatureRequirements(sl::Feature feature, sl::FeatureRequirements& requirements)
{
    requirements.flags = feature == sl::kFeatureDLSS ? sl::FeatureRequirementFlags::eD3D11Supported
                                                     : sl::FeatureRequirementFlags{};
    return feature == sl::kFeatureDLSS ? sl::Result::eOk : sl::Result::eErrorFeatureNotSupported;
}

sl::Result slGetFeatureVersion(sl::Feature, sl::FeatureVersion&) { return sl::Result::eErrorFeatureNotSupported; }
sl::Result slAllocateResources(sl::CommandBuffer*, sl::Feature, const sl::ViewportHandle&) { return sl::Result::eOk; }

sl::Result slFreeResources(sl::Feature feature, const sl::ViewportHandle& viewport)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (feature == sl::kFeatureDLSS)
        if (Viewport* vp = FindViewport(static_cast<uint32_t>(viewport), false))
            ReleaseFeature(*vp);
    return sl::Result::eOk;
}

sl::Result slUpgradeInterface(void**) { return sl::Result::eOk; }

sl::Result slGetNativeInterface(void* proxyInterface, void** baseInterface)
{
    if (!baseInterface)
        return sl::Result::eErrorMissingInputParameter;
    *baseInterface = proxyInterface;
    if (proxyInterface)
        static_cast<IUnknown*>(proxyInterface)->AddRef();
    return sl::Result::eOk;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        g_self = instance;
        DisableThreadLibraryCalls(instance);
    }
    return TRUE;
}
