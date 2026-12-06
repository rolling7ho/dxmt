#pragma once
#include "com/com_guid.hpp"
#include "d3d12.h"

struct MTL_TEMPORAL_UPSCALE_D3D12_DESC {
  UINT InputContentWidth;  // can be 0, which means full width
  UINT InputContentHeight; // can be 0, which means full height
  BOOL AutoExposure;
  BOOL InReset;
  BOOL DepthReversed;
  BOOL MotionVectorInDisplayRes;
  ID3D12Resource *Color;
  ID3D12Resource *Depth;
  ID3D12Resource *MotionVector;
  ID3D12Resource *Output;
  FLOAT MotionVectorScaleX;
  FLOAT MotionVectorScaleY;
  FLOAT PreExposure;
  ID3D12Resource *ExposureTexture;
  FLOAT JitterOffsetX;
  FLOAT JitterOffsetY;
  ID3D12Resource *ReactiveMask;
};

DEFINE_COM_INTERFACE("7c4a5c1d-92be-41b3-9f28-8e5a7c132d12", IMTLD3D12DeviceExt) : public IUnknown {
  virtual HRESULT STDMETHODCALLTYPE CheckFeatureSupport(
      UINT Feature, void *pFeatureSupportData, UINT FeatureSupportDataSize
  ) = 0;
};

DEFINE_COM_INTERFACE("c3a92e74-64b8-42c1-b8f0-5a4c1d9e0f12", IMTLD3D12CommandListExt) : public IUnknown {
  virtual void STDMETHODCALLTYPE TemporalUpscale(const MTL_TEMPORAL_UPSCALE_D3D12_DESC *pDesc) = 0;
};
