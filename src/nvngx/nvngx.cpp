#include "com/com_pointer.hpp"
#include "d3d11.h"
#include "d3d12.h"
#include "nvngx.hpp"
#include "log/log.hpp"
#include "nvngx_feature.hpp"
#include "nvngx_parameter.hpp"
#include "../d3d11/d3d11_interfaces.hpp"
#include "../d3d12/d3d12_interfaces.hpp"
#include "../dxgi/dxgi_interfaces.h"
#include "thread.hpp"
#include <cmath>
#include <memory>
#include <mutex>
#include <unordered_set>

namespace dxmt {
Logger Logger::s_instance("nvngx.log");
// Embedded marker so GmacD3D12.isGmacBuild distinguishes DXMT's nvngx.dll from vendor copies.
__attribute__((used)) static const char kDXMTNVNGXBuildMarker[] = "dxmt-nvngx";

namespace {

dxmt::mutex g_nvngx_mutex;
std::unordered_set<ParametersImpl *> g_owned_parameters;
std::unique_ptr<ParametersImpl> g_shared_capability_params;

inline NVNGX_RESULT
NVNGX_DLSS_GetOptimalSettingsCallback(NVNGXParameter *params) {
  unsigned int width;
  unsigned int height;
  unsigned int out_width;
  unsigned int out_height;
  float scale = 0.0f;
  NVNGX_PERFQUALITY perf_quality_value;

  if (!params || params->Get(NVNGX_Parameter_Width, &width) != NVNGX_RESULT_OK ||
      params->Get(NVNGX_Parameter_Height, &height) != NVNGX_RESULT_OK ||
      params->Get(NVNGX_Parameter_PerfQualityValue, (int *)&perf_quality_value) != NVNGX_RESULT_OK)
    return NVNGX_RESULT_FAIL;

  switch (perf_quality_value) {
  case NVNGX_PERFQUALITY_ULTRA_PERFORMANCE:
    scale = 1.0f / 3.0f;
    break;
  case NVNGX_PERFQUALITY_MAXPERF:
    scale = 0.5f;
    break;
  case NVNGX_PERFQUALITY_MAXQUALITY:
    scale = 1.0f / 1.5f;
    break;
  case NVNGX_PERFQUALITY_ULTRA_QUALITY:
    scale = 1.0f / 1.3f;
    break;
  case NVNGX_PERFQUALITY_DLAA:
    scale = 1.0f;
    break;
  default:
    scale = 58.0f / 100.0f;
    break;
  }

  out_width = (unsigned int)std::ceil(width * scale);
  out_height = (unsigned int)std::ceil(height * scale);

  params->Set(NVNGX_Parameter_Scale, scale);
  params->Set(NVNGX_Parameter_SuperSampling_ScaleFactor, scale);
  params->Set(NVNGX_Parameter_OutWidth, out_width);
  params->Set(NVNGX_Parameter_OutHeight, out_height);
  params->Set(NVNGX_Parameter_Sharpness, 0.0f);

  params->Set(NVNGX_Parameter_DLSS_Get_Dynamic_Min_Render_Width, (unsigned int)std::ceil(width / 3.0f));
  params->Set(NVNGX_Parameter_DLSS_Get_Dynamic_Min_Render_Height, (unsigned int)std::ceil(height / 3.0f));

  params->Set(NVNGX_Parameter_DLSS_Get_Dynamic_Max_Render_Width, width);
  params->Set(NVNGX_Parameter_DLSS_Get_Dynamic_Max_Render_Height, height);

  params->Set("DLSSMode", 1);

  params->Set(NVNGX_Parameter_DLSS_Hint_Render_Preset_DLAA, (unsigned int)0);
  params->Set(NVNGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality, (unsigned int)0);
  params->Set(NVNGX_Parameter_DLSS_Hint_Render_Preset_Quality, (unsigned int)0);
  params->Set(NVNGX_Parameter_DLSS_Hint_Render_Preset_Balanced, (unsigned int)0);
  params->Set(NVNGX_Parameter_DLSS_Hint_Render_Preset_Performance, (unsigned int)0);
  params->Set(NVNGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, (unsigned int)0);

  return NVNGX_RESULT_OK;
}

inline NVNGX_RESULT
NVNGX_DLSS_GetStatsCallback(NVNGXParameter *params) {
  if (params)
    params->Set("SizeInBytes", 0ull);
  return NVNGX_RESULT_OK;
}

void
PopulateCapabilityParameters(NVNGXParameter *out_parameters) {
  out_parameters->Set("SuperSampling.Available", 1u);
  out_parameters->Set(NVSDK_NGX_EParameter_SuperSampling_Available, 1u);
  out_parameters->Set("SuperSampling.MinDriverVersionMajor", 0);
  out_parameters->Set("SuperSampling.MinDriverVersionMinor", 0);

  out_parameters->Set("SuperSampling.NeedsUpdatedDriver", 0);
  out_parameters->Set("SuperSampling.FeatureInitResult", 1u);
  out_parameters->Set("Snippet.OptLevel", 0);
  out_parameters->Set("Snippet.IsDevBranch", 0);
  out_parameters->Set(NVNGX_Parameter_DLSSOptimalSettingsCallback, (void *)&NVNGX_DLSS_GetOptimalSettingsCallback);
  out_parameters->Set("DLSSGetStatsCallback", (void *)&NVNGX_DLSS_GetStatsCallback);
  out_parameters->Set(NVNGX_Parameter_Sharpness, 0.0f);
  out_parameters->Set(NVNGX_Parameter_MV_Scale_X, 1.0f);
  out_parameters->Set(NVNGX_Parameter_MV_Scale_Y, 1.0f);
  out_parameters->Set("MV.Offset.X", 0.0f);
  out_parameters->Set("MV.Offset.Y", 0.0f);
  out_parameters->Set(NVNGX_Parameter_DLSS_Exposure_Scale, 1.0f);
  out_parameters->Set(NVNGX_Parameter_PerfQualityValue, 2);

  out_parameters->Set("CreationNodeMask", 1);
  out_parameters->Set("VisibilityNodeMask", 1);
  out_parameters->Set("DLSS.Enable.Output.Subrects", 1);
  out_parameters->Set("RTXValue", 0);
}

NVNGX_RESULT
AllocateParametersCommon(NVNGXParameter **out_params, bool populate_capabilities) {
  if (!out_params)
    return NVNGX_RESULT_INVALID_PARAMETER;
  auto *params = new ParametersImpl();
  if (populate_capabilities)
    PopulateCapabilityParameters(params);
  {
    std::lock_guard<dxmt::mutex> lock(g_nvngx_mutex);
    g_owned_parameters.insert(params);
  }
  *out_params = params;
  return NVNGX_RESULT_OK;
}

NVNGX_RESULT
GetSharedParametersCommon(NVNGXParameter **out_params) {
  if (!out_params)
    return NVNGX_RESULT_INVALID_PARAMETER;
  std::lock_guard<dxmt::mutex> lock(g_nvngx_mutex);
  if (!g_shared_capability_params) {
    g_shared_capability_params = std::make_unique<ParametersImpl>();
    PopulateCapabilityParameters(g_shared_capability_params.get());
  }
  *out_params = g_shared_capability_params.get();
  return NVNGX_RESULT_OK;
}

NVNGX_RESULT
DestroyParametersCommon(NVNGXParameter *params) {
  if (!params)
    return NVNGX_RESULT_OK;
  auto *impl = static_cast<ParametersImpl *>(params);
  bool should_delete = false;
  {
    std::lock_guard<dxmt::mutex> lock(g_nvngx_mutex);
    if (g_shared_capability_params.get() == impl)
      return NVNGX_RESULT_OK;
    if (g_owned_parameters.erase(impl) > 0)
      should_delete = true;
  }
  if (should_delete)
    delete impl;
  return NVNGX_RESULT_OK;
}

void
ShutdownParametersCommon() {
  std::lock_guard<dxmt::mutex> lock(g_nvngx_mutex);
  for (auto *p : g_owned_parameters)
    delete p;
  g_owned_parameters.clear();
  g_shared_capability_params.reset();
}

NVNGX_RESULT
CreateDLSSFeatureCommon(ParametersImpl *parameters, unsigned int **out_handle) {
  if (!parameters || !out_handle)
    return NVNGX_RESULT_INVALID_PARAMETER;
  auto dlss = std::make_unique<DLSSFeature>();
  dlss->feature = NVNGX_FEATURE_SUPERSAMPLING;
  if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_Width, &dlss->width)))
    return NVNGX_RESULT_INVALID_PARAMETER;
  if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_Height, &dlss->height)))
    return NVNGX_RESULT_INVALID_PARAMETER;
  if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_OutWidth, &dlss->target_width)))
    return NVNGX_RESULT_INVALID_PARAMETER;
  if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_OutHeight, &dlss->target_height)))
    return NVNGX_RESULT_INVALID_PARAMETER;
  if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_PerfQualityValue, &dlss->quality)))
    dlss->quality = 0;
  if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_DLSS_Feature_Create_Flags, &dlss->flag)))
    dlss->flag = 0;
  if (NVNGX_FAILED(parameters->Get("DLSS.Enable.Output.Subrects", &dlss->enable_output_subrects)))
    dlss->enable_output_subrects = 0;

  *out_handle = &dlss.release()->handle;
  return NVNGX_RESULT_OK;
}

NVNGX_RESULT
ReleaseFeatureCommon(unsigned int *handle) {
  if (!handle)
    return NVNGX_RESULT_OK;
  switch (static_cast<CommonFeature *>((void *)handle)->feature) {
  case NVNGX_FEATURE_SUPERSAMPLING:
    delete static_cast<DLSSFeature *>((void *)handle);
    break;
  default:
    break;
  }
  return NVNGX_RESULT_OK;
}

NVNGX_RESULT
GetFeatureRequirementsCommon(
    const NVNGX_FeatureDiscoveryInfo *discovery_info, NVNGX_FeatureRequirement *requirement
) {
  if (!requirement || !discovery_info)
    return NVNGX_RESULT_INVALID_PARAMETER;
  if (discovery_info->FeatureID == NVNGX_FEATURE_SUPERSAMPLING) {
    requirement->FeatureSupported = NVNGX_FEATURE_SUPPORT_RESULT_SUPPORTED;
    requirement->MinHWArchitecture = 0;
    strcpy_s(requirement->MinOSVersion, "10.0.16299.0"); // v1709
    return NVNGX_RESULT_OK;
  }
  WARN("NVSDK_NGX_GetFeatureRequirements: unsupported feature ", discovery_info->FeatureID);
  requirement->FeatureSupported = NVNGX_FEATURE_SUPPORT_RESULT_UNSUPPORTED;
  return NVNGX_RESULT_FAIL;
}

} // namespace

/* ---------------- D3D11 NGX Exports ---------------- */

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_Init_Ext(
    unsigned long long id, const wchar_t *path, ID3D11Device *device, unsigned int sdk_version, const void *feature_info
) {
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_Init(
    unsigned long long id, const wchar_t *path, ID3D11Device *device, const void *feature_info, unsigned int sdk_version
) {
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_Init_ProjectID(
    const char *project, unsigned int engine_type, const char *engine_version, const wchar_t *path,
    ID3D11Device *device, unsigned int sdk_version, const void *feature_info
) {
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_Init_with_ProjectID(
    const char *project, unsigned int engine_type, const char *engine_version, const wchar_t *path,
    ID3D11Device *device, const void *feature_info, unsigned int sdk_version
) {
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_CreateFeature(
    ID3D11DeviceContext *context, unsigned int feature, NVNGXParameter *params, unsigned int **out_handle
) {
  if (!context || !params || !out_handle)
    return NVNGX_RESULT_INVALID_PARAMETER;
  auto parameters = static_cast<ParametersImpl *>(params);
  Com<IMTLD3D11ContextExt1> pCtxExt = nullptr;
  if (FAILED(context->QueryInterface(IID_PPV_ARGS(&pCtxExt))))
    return NVNGX_RESULT_INVALID_PARAMETER;
  if (feature == NVNGX_FEATURE_SUPERSAMPLING) {
    BOOL feature_supported = false;
    if (FAILED(pCtxExt->CheckFeatureSupport(MTL_FEATURE_METALFX_TEMPORAL_SCALER, &feature_supported, sizeof(feature_supported))))
      return NVNGX_RESULT_FEATURE_NOT_SUPPORTED;
    if (!feature_supported)
      return NVNGX_RESULT_FEATURE_NOT_SUPPORTED;
    return CreateDLSSFeatureCommon(parameters, out_handle);
  }

  ERR("NVSDK_NGX_D3D11_CreateFeature: feature ", feature, " not handled");
  return NVNGX_RESULT_FAIL;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_EvaluateFeature(
    ID3D11DeviceContext *context, const unsigned int *handle, NVNGXParameter *params, void *callback
) {
  if (!context || !handle || !params)
    return NVNGX_RESULT_INVALID_PARAMETER;
  auto parameters = static_cast<ParametersImpl *>(params);
  switch (static_cast<CommonFeature *>((void *)handle)->feature) {
  case NVNGX_FEATURE_SUPERSAMPLING: {
    auto dlss = static_cast<DLSSFeature *>((void *)handle);

    Com<IMTLD3D11ContextExt> pCtxExt = nullptr;
    if (FAILED(context->QueryInterface(IID_PPV_ARGS(&pCtxExt))))
      return NVNGX_RESULT_INVALID_PARAMETER;

    ID3D11Resource *input = nullptr, *output = nullptr, *depth = nullptr, *mv = nullptr, *exposure = nullptr;

    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_Color, &input)) || !input)
      return NVNGX_RESULT_INVALID_PARAMETER;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_Output, &output)) || !output)
      return NVNGX_RESULT_INVALID_PARAMETER;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_Depth, &depth)) || !depth)
      return NVNGX_RESULT_INVALID_PARAMETER;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_MotionVectors, &mv)) || !mv)
      return NVNGX_RESULT_INVALID_PARAMETER;
    parameters->Get(NVNGX_Parameter_ExposureTexture, &exposure);

    uint32_t width = dlss->width, height = dlss->height;
    parameters->Get(NVNGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, &width);
    parameters->Get(NVNGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, &height);
    if (width == 0)
      width = dlss->width;
    if (height == 0)
      height = dlss->height;

    MTL_TEMPORAL_UPSCALE_D3D11_DESC desc = {};
    desc.InputContentWidth = width;
    desc.InputContentHeight = height;

    desc.Color = input;
    desc.Output = output;
    desc.Depth = depth;
    desc.MotionVector = mv;
    desc.ExposureTexture = exposure;
    desc.DepthReversed = bool(dlss->flag & NVNGX_DLSS_FLAG_DEPTH_INVERTED);
    desc.AutoExposure = bool(dlss->flag & NVNGX_DLSS_FLAG_AUTO_EXPOSURE);
    desc.MotionVectorInDisplayRes = !bool(dlss->flag & NVNGX_DLSS_FLAG_MV_LOWRES);

    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_Jitter_Offset_X, &desc.JitterOffsetX)))
      desc.JitterOffsetX = 0.0f;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_Jitter_Offset_Y, &desc.JitterOffsetY)))
      desc.JitterOffsetY = 0.0f;

    int reset = 0;
    parameters->Get(NVNGX_Parameter_Reset, &reset);
    desc.InReset = reset;

    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_MV_Scale_X, &desc.MotionVectorScaleX)))
      desc.MotionVectorScaleX = 1.0f;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_MV_Scale_Y, &desc.MotionVectorScaleY)))
      desc.MotionVectorScaleY = 1.0f;
    float pre_exposure = 1.0f;
    float exposure_scale = 1.0f;
    parameters->Get(NVNGX_Parameter_DLSS_Pre_Exposure, &pre_exposure);
    parameters->Get(NVNGX_Parameter_DLSS_Exposure_Scale, &exposure_scale);
    desc.PreExposure = pre_exposure * exposure_scale;

    pCtxExt->TemporalUpscale(&desc);
    return NVNGX_RESULT_OK;
  }
  default:
    break;
  }
  return NVNGX_RESULT_FAIL;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_Shutdown() {
  ShutdownParametersCommon();
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_Shutdown1(ID3D11Device *device) {
  ShutdownParametersCommon();
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_GetScratchBufferSize(unsigned int feature, const NVNGXParameter *params, size_t *out_size) {
  if (out_size)
    *out_size = 0;
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_ReleaseFeature(unsigned int *handle) {
  return ReleaseFeatureCommon(handle);
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_DestroyParameters(NVNGXParameter *params) {
  return DestroyParametersCommon(params);
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_AllocateParameters(NVNGXParameter **out_params) {
  return AllocateParametersCommon(out_params, false);
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_GetCapabilityParameters(NVNGXParameter **out_params) {
  return AllocateParametersCommon(out_params, true);
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_GetParameters(NVNGXParameter **out_params) {
  return GetSharedParametersCommon(out_params);
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_PopulateParameters_Impl(NVNGXParameter *params) {
  if (!params)
    return NVNGX_RESULT_INVALID_PARAMETER;
  PopulateCapabilityParameters(params);
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D11_GetFeatureRequirements(
    IDXGIAdapter *adapter, const NVNGX_FeatureDiscoveryInfo *discovery_info,
    NVNGX_FeatureRequirement *requirement
) {
  return GetFeatureRequirementsCommon(discovery_info, requirement);
}

/* ---------------- D3D12 NGX Exports ---------------- */

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_Init_Ext(
    unsigned long long id, const wchar_t *path, ID3D12Device *device, unsigned int sdk_version, const void *feature_info
) {
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_Init(
    unsigned long long id, const wchar_t *path, ID3D12Device *device, const void *feature_info, unsigned int sdk_version
) {
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_Init_ProjectID(
    const char *project, unsigned int engine_type, const char *engine_version, const wchar_t *path,
    ID3D12Device *device, unsigned int sdk_version, const void *feature_info
) {
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_Init_with_ProjectID(
    const char *project, unsigned int engine_type, const char *engine_version, const wchar_t *path,
    ID3D12Device *device, const void *feature_info, unsigned int sdk_version
) {
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_CreateFeature(
    ID3D12GraphicsCommandList *cmdlist, unsigned int feature, NVNGXParameter *params, unsigned int **out_handle
) {
  if (!cmdlist || !params || !out_handle)
    return NVNGX_RESULT_INVALID_PARAMETER;
  auto parameters = static_cast<ParametersImpl *>(params);
  Com<IMTLD3D12CommandListExt> pCmdExt = nullptr;
  if (FAILED(cmdlist->QueryInterface(IID_PPV_ARGS(&pCmdExt))))
    return NVNGX_RESULT_INVALID_PARAMETER;
  Com<ID3D12Device> device = nullptr;
  if (FAILED(cmdlist->GetDevice(IID_PPV_ARGS(&device))))
    return NVNGX_RESULT_INVALID_PARAMETER;
  Com<IMTLD3D12DeviceExt> pDevExt = nullptr;
  if (FAILED(device->QueryInterface(IID_PPV_ARGS(&pDevExt))))
    return NVNGX_RESULT_INVALID_PARAMETER;

  if (feature == NVNGX_FEATURE_SUPERSAMPLING) {
    BOOL feature_supported = FALSE;
    if (FAILED(pDevExt->CheckFeatureSupport(MTL_FEATURE_METALFX_TEMPORAL_SCALER, &feature_supported, sizeof(feature_supported))))
      return NVNGX_RESULT_FEATURE_NOT_SUPPORTED;
    if (!feature_supported)
      return NVNGX_RESULT_FEATURE_NOT_SUPPORTED;
    return CreateDLSSFeatureCommon(parameters, out_handle);
  }

  ERR("NVSDK_NGX_D3D12_CreateFeature: feature ", feature, " not handled");
  return NVNGX_RESULT_FAIL;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_EvaluateFeature(
    ID3D12GraphicsCommandList *cmdlist, const unsigned int *handle, NVNGXParameter *params, void *callback
) {
  if (!cmdlist || !handle || !params)
    return NVNGX_RESULT_INVALID_PARAMETER;
  auto parameters = static_cast<ParametersImpl *>(params);
  switch (static_cast<CommonFeature *>((void *)handle)->feature) {
  case NVNGX_FEATURE_SUPERSAMPLING: {
    auto dlss = static_cast<DLSSFeature *>((void *)handle);

    Com<IMTLD3D12CommandListExt> pCmdExt = nullptr;
    if (FAILED(cmdlist->QueryInterface(IID_PPV_ARGS(&pCmdExt))))
      return NVNGX_RESULT_INVALID_PARAMETER;

    ID3D12Resource *input = nullptr, *output = nullptr, *depth = nullptr, *mv = nullptr;
    ID3D12Resource *exposure = nullptr, *reactive = nullptr;

    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_Color, &input)) || !input)
      return NVNGX_RESULT_INVALID_PARAMETER;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_Output, &output)) || !output)
      return NVNGX_RESULT_INVALID_PARAMETER;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_Depth, &depth)) || !depth)
      return NVNGX_RESULT_INVALID_PARAMETER;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_MotionVectors, &mv)) || !mv)
      return NVNGX_RESULT_INVALID_PARAMETER;
    parameters->Get(NVNGX_Parameter_ExposureTexture, &exposure);
    parameters->Get(NVNGX_Parameter_DLSS_Input_Bias_Current_Color_Mask, &reactive);

    uint32_t width = dlss->width, height = dlss->height;
    parameters->Get(NVNGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, &width);
    parameters->Get(NVNGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, &height);
    if (width == 0)
      width = dlss->width;
    if (height == 0)
      height = dlss->height;

    MTL_TEMPORAL_UPSCALE_D3D12_DESC desc = {};
    desc.InputContentWidth = width;
    desc.InputContentHeight = height;
    desc.Color = input;
    desc.Output = output;
    desc.Depth = depth;
    desc.MotionVector = mv;
    desc.ExposureTexture = exposure;
    desc.ReactiveMask = reactive;
    desc.DepthReversed = bool(dlss->flag & NVNGX_DLSS_FLAG_DEPTH_INVERTED);
    desc.AutoExposure = bool(dlss->flag & NVNGX_DLSS_FLAG_AUTO_EXPOSURE);
    desc.MotionVectorInDisplayRes = !bool(dlss->flag & NVNGX_DLSS_FLAG_MV_LOWRES);

    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_Jitter_Offset_X, &desc.JitterOffsetX)))
      desc.JitterOffsetX = 0.0f;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_Jitter_Offset_Y, &desc.JitterOffsetY)))
      desc.JitterOffsetY = 0.0f;

    int reset = 0;
    parameters->Get(NVNGX_Parameter_Reset, &reset);
    desc.InReset = reset;

    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_MV_Scale_X, &desc.MotionVectorScaleX)))
      desc.MotionVectorScaleX = 1.0f;
    if (NVNGX_FAILED(parameters->Get(NVNGX_Parameter_MV_Scale_Y, &desc.MotionVectorScaleY)))
      desc.MotionVectorScaleY = 1.0f;
    float pre_exposure = 1.0f;
    float exposure_scale = 1.0f;
    parameters->Get(NVNGX_Parameter_DLSS_Pre_Exposure, &pre_exposure);
    parameters->Get(NVNGX_Parameter_DLSS_Exposure_Scale, &exposure_scale);
    desc.PreExposure = pre_exposure * exposure_scale;

    pCmdExt->TemporalUpscale(&desc);
    return NVNGX_RESULT_OK;
  }
  default:
    break;
  }
  return NVNGX_RESULT_FAIL;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_Shutdown() {
  ShutdownParametersCommon();
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_Shutdown1(ID3D12Device *device) {
  ShutdownParametersCommon();
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_GetScratchBufferSize(unsigned int feature, const NVNGXParameter *params, size_t *out_size) {
  if (out_size)
    *out_size = 0;
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_ReleaseFeature(unsigned int *handle) {
  return ReleaseFeatureCommon(handle);
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_DestroyParameters(NVNGXParameter *params) {
  return DestroyParametersCommon(params);
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_AllocateParameters(NVNGXParameter **out_params) {
  return AllocateParametersCommon(out_params, false);
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_GetCapabilityParameters(NVNGXParameter **out_params) {
  return AllocateParametersCommon(out_params, true);
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_GetParameters(NVNGXParameter **out_params) {
  return GetSharedParametersCommon(out_params);
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_PopulateParameters_Impl(NVNGXParameter *params) {
  if (!params)
    return NVNGX_RESULT_INVALID_PARAMETER;
  PopulateCapabilityParameters(params);
  return NVNGX_RESULT_OK;
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_D3D12_GetFeatureRequirements(
    IDXGIAdapter *adapter, const NVNGX_FeatureDiscoveryInfo *discovery_info,
    NVNGX_FeatureRequirement *requirement
) {
  return GetFeatureRequirementsCommon(discovery_info, requirement);
}

NVNGX_API NVNGX_RESULT
NVSDK_NGX_UpdateFeature(const void *app_id, const unsigned int feature) {
  return NVNGX_RESULT_OK;
}

extern "C" BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason,
                               LPVOID reserved) {
  if (reason != DLL_PROCESS_ATTACH)
    return TRUE;

  DisableThreadLibraryCalls(instance);

  if (FAILED(DXGIGetDebugInterface1(0, DXMT_NVEXT_GUID, nullptr))) {
    return FALSE;
  }

  return TRUE;
}

}; // namespace dxmt
