/*
 * Copyright 2026 Feifan He for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include "d3d12_device.hpp"
#include "d3d12_pageable.hpp"
#include "d3d12_pipeline.hpp"
#include "dxmt_format.hpp"
#include "dxmt_pipeline_stats.hpp"
#include "../d3d10/d3d10_blob.hpp"
#include "com/com_object.hpp"
#include "com/com_pointer.hpp"
#include "sha1/sha1_util.hpp"
#include "DXBCParser/BlobContainer.h"
#include "DXBCParser/DXBCUtils.h"
#include <atomic>
#include <chrono>
#include <cstring>
#include <vector>

namespace dxmt {

constexpr WMTCompareFunction kCompareFunctionMap[] = {
    WMTCompareFunctionNever, // padding 0
    WMTCompareFunctionNever, // 1 - 1
    WMTCompareFunctionLess,    WMTCompareFunctionEqual,    WMTCompareFunctionLessEqual,
    WMTCompareFunctionGreater, WMTCompareFunctionNotEqual, WMTCompareFunctionGreaterEqual,
    WMTCompareFunctionAlways // 8 - 1
};

constexpr WMTStencilOperation kStencilOperationMap[] = {
    WMTStencilOperationZero, // invalid
    WMTStencilOperationKeep,
    WMTStencilOperationZero,
    WMTStencilOperationReplace,
    // D3D11_STENCIL_OP_INCR_SAT: Increment the stencil value by 1, and clamp
    // the result.
    WMTStencilOperationIncrementClamp,
    WMTStencilOperationDecrementClamp,
    WMTStencilOperationInvert,
    // D3D11_STENCIL_OP_INCR:Increment the stencil value by 1, and wrap the
    // result if necessary.

    WMTStencilOperationIncrementWrap,
    WMTStencilOperationDecrementWrap,

};

constexpr WMTBlendOperation kBlendOpMap[] = {
    WMTBlendOperationAdd, // padding 0
    WMTBlendOperationAdd, WMTBlendOperationSubtract, WMTBlendOperationReverseSubtract,
    WMTBlendOperationMin, WMTBlendOperationMax,
};

constexpr WMTLogicOperation kLogicOpMap[] = {
    WMTLogicOperationClear,        WMTLogicOperationSet,         WMTLogicOperationCopy,
    WMTLogicOperationCopyInverted, WMTLogicOperationNoOp,        WMTLogicOperationInvert,
    WMTLogicOperationAnd,          WMTLogicOperationNand,        WMTLogicOperationOr,
    WMTLogicOperationNor,          WMTLogicOperationXor,         WMTLogicOperationEquiv,
    WMTLogicOperationAndReverse,   WMTLogicOperationAndInverted, WMTLogicOperationOrReverse,
    WMTLogicOperationOrInverted,
};

constexpr WMTBlendFactor kBlendFactorMap[] = {
    WMTBlendFactorZero, // padding 0
    WMTBlendFactorZero,
    WMTBlendFactorOne,
    WMTBlendFactorSourceColor,
    WMTBlendFactorOneMinusSourceColor,
    WMTBlendFactorSourceAlpha,
    WMTBlendFactorOneMinusSourceAlpha,
    WMTBlendFactorDestinationAlpha,
    WMTBlendFactorOneMinusDestinationAlpha,
    WMTBlendFactorDestinationColor,
    WMTBlendFactorOneMinusDestinationColor,
    WMTBlendFactorSourceAlphaSaturated,
    WMTBlendFactorZero,       // invalid,12
    WMTBlendFactorZero,       // invalid,13
    WMTBlendFactorBlendColor, // BLEND_FACTOR
    WMTBlendFactorOneMinusBlendColor,
    WMTBlendFactorSource1Color,
    WMTBlendFactorOneMinusSource1Color,
    WMTBlendFactorSource1Alpha,
    WMTBlendFactorOneMinusSource1Alpha,
    WMTBlendFactorBlendAlpha,
    WMTBlendFactorOneMinusBlendAlpha,
};

constexpr WMTBlendFactor kBlendAlphaFactorMap[] = {
    WMTBlendFactorZero, // padding 0
    WMTBlendFactorZero,
    WMTBlendFactorOne,
    WMTBlendFactorSourceColor,
    WMTBlendFactorOneMinusSourceColor,
    WMTBlendFactorSourceAlpha,
    WMTBlendFactorOneMinusSourceAlpha,
    WMTBlendFactorDestinationAlpha,
    WMTBlendFactorOneMinusDestinationAlpha,
    WMTBlendFactorDestinationColor,
    WMTBlendFactorOneMinusDestinationColor,
    WMTBlendFactorSourceAlphaSaturated,
    WMTBlendFactorZero,       // invalid,12
    WMTBlendFactorZero,       // invalid,13
    WMTBlendFactorBlendAlpha, // BLEND_FACTOR
    WMTBlendFactorOneMinusBlendAlpha,
    WMTBlendFactorSource1Color,
    WMTBlendFactorOneMinusSource1Color,
    WMTBlendFactorSource1Alpha,
    WMTBlendFactorOneMinusSource1Alpha,
};

constexpr WMTColorWriteMask kColorWriteMaskMap[] = {
    // 0000
    WMTColorWriteMaskNone,
    // 0001
    WMTColorWriteMaskRed,
    // 0010
    WMTColorWriteMaskGreen,
    // 0011,
    WMTColorWriteMaskRed | WMTColorWriteMaskGreen,
    // 0100
    WMTColorWriteMaskBlue,
    // 0101
    WMTColorWriteMaskBlue | WMTColorWriteMaskRed,
    // 0110
    WMTColorWriteMaskBlue | WMTColorWriteMaskGreen,
    // 0111
    WMTColorWriteMaskBlue | WMTColorWriteMaskRed | WMTColorWriteMaskGreen,

    // 1000
    WMTColorWriteMaskAlpha,
    // 1001
    WMTColorWriteMaskAlpha | WMTColorWriteMaskRed,
    // 1010
    WMTColorWriteMaskAlpha | WMTColorWriteMaskGreen,
    // 1011,
    WMTColorWriteMaskAlpha | WMTColorWriteMaskRed | WMTColorWriteMaskGreen,
    // 1100
    WMTColorWriteMaskAlpha | WMTColorWriteMaskBlue,
    // 0101
    WMTColorWriteMaskAlpha | WMTColorWriteMaskBlue | WMTColorWriteMaskRed,
    // 1110
    WMTColorWriteMaskAlpha | WMTColorWriteMaskBlue | WMTColorWriteMaskGreen,
    // 1111
    WMTColorWriteMaskAlpha | WMTColorWriteMaskBlue | WMTColorWriteMaskRed | WMTColorWriteMaskGreen,
};

HRESULT
ExtractMTLInputLayoutElements(
    MTLD3D12Device *device, const void *pShaderBytecodeWithInputSignature,
    const D3D12_INPUT_ELEMENT_DESC *pInputElementDescs, uint32_t NumElements, SM50_IA_INPUT_ELEMENT *pInputLayout,
    uint32_t *pNumElementsOut
) {

  using namespace microsoft;
  uint16_t append_offset[32] = {0};
  uint32_t register_mask = 0;

  CSignatureParser parser;
  HRESULT hr = DXBCGetInputSignature(pShaderBytecodeWithInputSignature, &parser);
  if (FAILED(hr)) {
    return hr;
  }
  const D3D11_SIGNATURE_PARAMETER *pParameters;
  auto num_parameters = parser.GetParameters(&pParameters);

  UINT attribute_count = 0;
  for (UINT j = 0; j < NumElements; j++) {
    auto &desc = pInputElementDescs[j];

    MTL_DXGI_FORMAT_DESC metal_format;
    if (FAILED(MTLQueryDXGIFormat(device->GetMTLDevice(), desc.Format, metal_format))) {
      ERR("CreateInputLayout: Unsupported vertex format: ", desc.Format);
      return E_FAIL;
    }

    if (!metal_format.AttributeFormat) {
      ERR("CreateInputLayout: Unsupported vertex format: ", desc.Format);
      return E_INVALIDARG;
    }
    if (!metal_format.BytesPerTexel) {
      ERR("CreateInputLayout: not an ordinary or packed format: ", desc.Format);
      return E_INVALIDARG;
    }
    auto aligned_byte_offset = desc.AlignedByteOffset == D3D11_APPEND_ALIGNED_ELEMENT
                                   ? align(append_offset[desc.InputSlot], std::min(4u, metal_format.BytesPerTexel))
                                   : desc.AlignedByteOffset;
    append_offset[desc.InputSlot] = aligned_byte_offset + metal_format.BytesPerTexel;

    auto pSig = std::find_if(pParameters, pParameters + num_parameters, [&](const D3D11_SIGNATURE_PARAMETER &inputSig) {
      return desc.SemanticIndex == inputSig.SemanticIndex && strcasecmp(desc.SemanticName, inputSig.SemanticName) == 0;
    });
    if (pSig == pParameters + num_parameters)
      continue; // shader has no such input register, so skip it
    auto &inputSig = *pSig;
    auto &attribute = pInputLayout[attribute_count++];

    attribute.format = metal_format.AttributeFormat;

    attribute.slot = desc.InputSlot;
    attribute.reg = inputSig.Register;
    attribute.aligned_byte_offset = aligned_byte_offset;
    // the layout stride is provided in IASetVertexBuffer
    attribute.step_function = desc.InputSlotClass;
    attribute.step_rate =
        desc.InputSlotClass == D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA ? desc.InstanceDataStepRate : 1;
    register_mask |= (1 << inputSig.Register);
  }
  for (UINT i = 0; i < num_parameters; i++) {
    auto &inputSig = pParameters[i];
    if (inputSig.SystemValue != D3D10_SB_NAME_UNDEFINED)
      continue; // ignore SIV & SGV
    if (!(register_mask & (1 << inputSig.Register))) {
      WARN(
          "CreateInputLayout: Vertex shader expects ", inputSig.SemanticName, "_", inputSig.SemanticIndex,
          " but it's not in input layout element descriptors"
      );
      return E_INVALIDARG;
    }
  }
  *pNumElementsOut = attribute_count;

  return S_OK;
}

HRESULT
MTLD3D12PipelineState::InitializeShader(
    D3D12_SHADER_BYTECODE Bytecode, sm50_shader_t *ppShader, struct MTL_SHADER_REFLECTION *pRefl
) {
  using namespace microsoft;
  HRESULT hr;
  CDXBCParser Parser;
  if (FAILED(hr = Parser.ReadDXBC(Bytecode.pShaderBytecode, Bytecode.BytecodeLength)))
    return hr;

  SM50Error error;
  if (SM50Initialize(Bytecode.pShaderBytecode, Bytecode.BytecodeLength, ppShader, pRefl, &error)) {
    ERR("Failed to initialize shader: ", SM50GetErrorMessageString(error));
    return E_FAIL;
  }

  return S_OK;
}

class MTLD3D12GraphicsPipelineStateImpl : public MTLD3D12Pageable<MTLD3D12GraphicsPipelineState>,
                                          public D3D12PipelineWork {
protected:
  struct VertexStageTask : public D3D12PipelineWork {
    MTLD3D12GraphicsPipelineStateImpl *owner = nullptr;
    std::atomic_bool done{false};

    D3D12PipelineWork *
    RunPipelineWork() override {
      owner->CompileVertexStage();
      return this;
    }
    bool
    GetIsDone() override {
      return done.load(std::memory_order_acquire);
    }
    void
    SetIsDone(bool state) override {
      done.store(state, std::memory_order_release);
    }
  };

  struct PixelStageTask : public D3D12PipelineWork {
    MTLD3D12GraphicsPipelineStateImpl *owner = nullptr;
    std::atomic_bool done{false};

    D3D12PipelineWork *
    RunPipelineWork() override {
      owner->CompilePixelStage();
      return this;
    }
    bool
    GetIsDone() override {
      return done.load(std::memory_order_acquire);
    }
    void
    SetIsDone(bool state) override {
      done.store(state, std::memory_order_release);
    }
  };

  MTL_SHADER_REFLECTION ref_vs{};
  MTL_SHADER_REFLECTION ref_ps{};

  WMT::Reference<WMT::DepthStencilState> dsso;
  WMT::Reference<WMT::DepthStencilState> dsso_depth_readonly;
  WMT::Reference<WMT::DepthStencilState> dsso_stencil_readonly;
  WMT::Reference<WMT::DepthStencilState> dsso_readonly;
  WMT::Reference<WMT::DepthStencilState> dsso_no_stencil;
  WMT::Reference<WMT::DepthStencilState> dsso_readonly_no_stencil;

  WMTRenderPipelineInfo info_{};
  bool has_ps_ = false;
  bool dual_source_blending_ = false;
  bool alpha_to_coverage_requested_ = false;
  uint32_t sample_mask_ = 0xffffffffu;
  uint32_t num_rtvs_ = 0;

  std::vector<uint8_t> vs_bytecode_;
  std::vector<uint8_t> ps_bytecode_;
  std::vector<SM50_IA_INPUT_ELEMENT> ia_elements_;
  Com<MTLD3D12RootSignature, false> root_signature_;

  Sha1Digest vs_sha1_{};
  Sha1Digest ps_sha1_{};

  WMT::Reference<WMT::Function> vs_func_;
  WMT::Reference<WMT::Function> ps_func_;

  VertexStageTask vs_task_;
  PixelStageTask ps_task_;

  std::atomic_bool ready_{false};
  bool async_submitted_ = false;

public:
  MTLD3D12GraphicsPipelineStateImpl(MTLD3D12Device *pDevice) :
      MTLD3D12Pageable<MTLD3D12GraphicsPipelineState>(pDevice) {
    IsComputePipelineState = FALSE;
    vs_task_.owner = this;
    ps_task_.owner = this;
  }

  bool
  BlendFactorIsDualSource(D3D12_BLEND Blend) {
    return (Blend >= D3D12_BLEND_SRC1_COLOR) && (Blend <= D3D12_BLEND_INV_SRC1_ALPHA);
  }

  template <typename RenderPipelineInfo>
  HRESULT
  InitializePSO(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc, RenderPipelineInfo &info, bool &dual_source_blending) {
    HRESULT hr;
    MTL_DXGI_FORMAT_DESC format_desc;
    uint32_t effective_dual_source_rtvs = 0;
    for (unsigned i = 0; i < pDesc->NumRenderTargets; i++) {
      if (pDesc->RTVFormats[i] == DXGI_FORMAT_UNKNOWN)
        continue;
      if (i >= 2 && dual_source_blending)
        break;
      auto &rt = info.colors[i];
      auto Format = pDesc->RTVFormats[i];
      if (FAILED(hr = MTLQueryDXGIFormat(device_->GetMTLDevice(), Format, format_desc))) {
        return hr;
      }
      rt.pixel_format = format_desc.PixelFormat;

      auto renderTarget = pDesc->BlendState.RenderTarget[pDesc->BlendState.IndependentBlendEnable ? i : 0];

      if (renderTarget.BlendEnable && renderTarget.LogicOpEnable)
        return E_INVALIDARG;

      if (pDesc->BlendState.IndependentBlendEnable && renderTarget.LogicOpEnable)
        return E_INVALIDARG;

      rt.write_mask = kColorWriteMaskMap[renderTarget.RenderTargetWriteMask];

      if (rt.pixel_format == WMTPixelFormatRGB9E5Float)
        rt.write_mask = (rt.write_mask & ~WMTColorWriteMaskAlpha) ? WMTColorWriteMaskAll : 0;

      if (renderTarget.BlendEnable) {
        if (!any_bit_set(device_->GetMTLPixelFormatCapability(rt.pixel_format) & FormatCapability::Blend)) {
          WARN("CreateGraphicsPipelineState: pixel format ", rt.pixel_format, " is not blendable");
          return E_INVALIDARG;
        }
        if (BlendFactorIsDualSource(renderTarget.SrcBlendAlpha) || BlendFactorIsDualSource(renderTarget.SrcBlend) ||
            BlendFactorIsDualSource(renderTarget.DestBlendAlpha) || BlendFactorIsDualSource(renderTarget.DestBlend)) {
          dual_source_blending = true;
        }
        rt.alpha_blend_operation = kBlendOpMap[renderTarget.BlendOpAlpha];
        rt.rgb_blend_operation = kBlendOpMap[renderTarget.BlendOp];
        rt.blending_enabled = renderTarget.BlendEnable;
        rt.src_alpha_blend_factor = kBlendAlphaFactorMap[renderTarget.SrcBlendAlpha];
        rt.src_rgb_blend_factor = kBlendFactorMap[renderTarget.SrcBlend];
        rt.dst_alpha_blend_factor = kBlendAlphaFactorMap[renderTarget.DestBlendAlpha];
        rt.dst_rgb_blend_factor = kBlendFactorMap[renderTarget.DestBlend];
      }
      if (i < 2)
        effective_dual_source_rtvs++;
    }

    if (dual_source_blending && effective_dual_source_rtvs > 1)
      return E_INVALIDARG;

    if (pDesc->DSVFormat != DXGI_FORMAT_UNKNOWN) {
      if (FAILED(hr = MTLQueryDXGIFormat(device_->GetMTLDevice(), pDesc->DSVFormat, format_desc))) {
        return hr;
      }
      auto dsv_flags = DepthStencilPlanarFlags(format_desc.PixelFormat);
      if (dsv_flags & 1)
        info.depth_pixel_format = format_desc.PixelFormat;
      if (dsv_flags & 2)
        info.stencil_pixel_format = format_desc.PixelFormat;
    }

    if constexpr (std::is_same_v<RenderPipelineInfo, WMTRenderPipelineInfo>) {
      switch (pDesc->PrimitiveTopologyType) {
      case D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT:
        info.input_primitive_topology = WMTPrimitiveTopologyClassPoint;
        break;
      case D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE:
        info.input_primitive_topology = WMTPrimitiveTopologyClassLine;
        break;
      case D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE:
      case D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH:
        info.input_primitive_topology = WMTPrimitiveTopologyClassTriangle;
        break;
      default:
        break;
      }
    }

    info.raster_sample_count = pDesc->SampleDesc.Count;
    info.support_indirect_command_buffers = true;

    return S_OK;
  }

  void
  InitializeDSSO(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc) {
    WMTDepthStencilInfo info{};
    info.depth_compare_function = WMTCompareFunctionAlways;
    info.depth_write_enabled = false;
    info.front_stencil.enabled = false;
    info.back_stencil.enabled = false;
    if (pDesc->DepthStencilState.DepthEnable) {
      info.depth_compare_function = kCompareFunctionMap[pDesc->DepthStencilState.DepthFunc];
      info.depth_write_enabled = pDesc->DepthStencilState.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ALL;
    }

    if (pDesc->DepthStencilState.StencilEnable) {
      info.front_stencil.enabled = true;
      info.back_stencil.enabled = true;

      info.front_stencil.depth_stencil_pass_op = kStencilOperationMap[pDesc->DepthStencilState.FrontFace.StencilPassOp];
      info.front_stencil.stencil_fail_op = kStencilOperationMap[pDesc->DepthStencilState.FrontFace.StencilFailOp];
      info.front_stencil.depth_fail_op = kStencilOperationMap[pDesc->DepthStencilState.FrontFace.StencilDepthFailOp];
      info.front_stencil.stencil_compare_function = kCompareFunctionMap[pDesc->DepthStencilState.FrontFace.StencilFunc];
      info.front_stencil.write_mask = pDesc->DepthStencilState.StencilWriteMask;
      info.front_stencil.read_mask = pDesc->DepthStencilState.StencilReadMask;

      info.back_stencil.depth_stencil_pass_op = kStencilOperationMap[pDesc->DepthStencilState.BackFace.StencilPassOp];
      info.back_stencil.stencil_fail_op = kStencilOperationMap[pDesc->DepthStencilState.BackFace.StencilFailOp];
      info.back_stencil.depth_fail_op = kStencilOperationMap[pDesc->DepthStencilState.BackFace.StencilDepthFailOp];
      info.back_stencil.stencil_compare_function = kCompareFunctionMap[pDesc->DepthStencilState.BackFace.StencilFunc];
      info.back_stencil.write_mask = pDesc->DepthStencilState.StencilWriteMask;
      info.back_stencil.read_mask = pDesc->DepthStencilState.StencilReadMask;
    }

    dsso = device_->GetOrCreateDepthStencilState(info);
    {
      auto info_depth_readonly = info;
      info_depth_readonly.depth_write_enabled = false;
      dsso_depth_readonly = device_->GetOrCreateDepthStencilState(info_depth_readonly);
    }
    {
      auto info_stencil_readonly = info;
      info_stencil_readonly.back_stencil.stencil_fail_op = WMTStencilOperationKeep;
      info_stencil_readonly.back_stencil.depth_stencil_pass_op = WMTStencilOperationKeep;
      info_stencil_readonly.back_stencil.depth_fail_op = WMTStencilOperationKeep;
      info_stencil_readonly.front_stencil.stencil_fail_op = WMTStencilOperationKeep;
      info_stencil_readonly.front_stencil.depth_stencil_pass_op = WMTStencilOperationKeep;
      info_stencil_readonly.front_stencil.depth_fail_op = WMTStencilOperationKeep;
      dsso_stencil_readonly = device_->GetOrCreateDepthStencilState(info_stencil_readonly);
    }
    {
      auto info_readonly = info;
      info_readonly.depth_write_enabled = false;
      info_readonly.back_stencil.stencil_fail_op = WMTStencilOperationKeep;
      info_readonly.back_stencil.depth_stencil_pass_op = WMTStencilOperationKeep;
      info_readonly.back_stencil.depth_fail_op = WMTStencilOperationKeep;
      info_readonly.front_stencil.stencil_fail_op = WMTStencilOperationKeep;
      info_readonly.front_stencil.depth_stencil_pass_op = WMTStencilOperationKeep;
      info_readonly.front_stencil.depth_fail_op = WMTStencilOperationKeep;
      dsso_readonly = device_->GetOrCreateDepthStencilState(info_readonly);
    }
    {
      auto info_nostencil = info;
      info_nostencil.back_stencil.enabled = false;
      info_nostencil.front_stencil.enabled = false;
      dsso_no_stencil = device_->GetOrCreateDepthStencilState(info_nostencil);
    }
    {
      auto info_nostencil = info;
      info_nostencil.depth_write_enabled = false;
      info_nostencil.back_stencil.enabled = false;
      info_nostencil.front_stencil.enabled = false;
      dsso_readonly_no_stencil = device_->GetOrCreateDepthStencilState(info_nostencil);
    }
  }

  void
  InitializeRasterizerState(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc) {
    fill_mode =
        pDesc->RasterizerState.FillMode == D3D12_FILL_MODE_SOLID ? WMTTriangleFillModeFill : WMTTriangleFillModeLines;
    switch (pDesc->RasterizerState.CullMode) {
    case D3D12_CULL_MODE_BACK:
      cull_mode = WMTCullModeBack;
      break;
    case D3D12_CULL_MODE_FRONT:
      cull_mode = WMTCullModeFront;
      break;
    case D3D12_CULL_MODE_NONE:
      cull_mode = WMTCullModeNone;
      break;
    }
    depth_clip_mode = pDesc->RasterizerState.DepthClipEnable ? WMTDepthClipModeClip : WMTDepthClipModeClamp;
    depth_bias = pDesc->RasterizerState.DepthBias;
    scole_scale = pDesc->RasterizerState.SlopeScaledDepthBias;
    depth_bias_clamp = pDesc->RasterizerState.DepthBiasClamp;
    winding = pDesc->RasterizerState.FrontCounterClockwise ? WMTWindingCounterClockwise : WMTWindingClockwise;
    forced_sample_count = pDesc->RasterizerState.ForcedSampleCount;
  }

  void
  CompileVertexStage() {
    auto pool = WMT::MakeAutoreleasePool();
    auto metal = device_->GetMTLDevice();

    SM50_SHADER_COMMON_DATA common{};
    common.flags = {};
    common.type = SM50_SHADER_COMMON;
    common.metal_version = SM50_SHADER_METAL_310;
    common.next = nullptr;

    SM50_SHADER_IA_INPUT_LAYOUT_DATA data_ia_layout{};
    data_ia_layout.type = SM50_SHADER_IA_INPUT_LAYOUT;
    data_ia_layout.index_buffer_format = SM50_INDEX_BUFFER_FORMAT_NONE;
    data_ia_layout.num_elements = static_cast<uint32_t>(ia_elements_.size());
    data_ia_layout.elements = ia_elements_.data();
    data_ia_layout.slot_mask = slot_mask;
    data_ia_layout.next = &common;

    SM50_SHADER_ROOT_SIGNATURE_DATA rootsig{};
    rootsig.type = SM50_SHADER_ROOT_SIGNATURE;
    if (root_signature_) {
      rootsig.bytecode_length = root_signature_->GetBlob(&rootsig.bytecode);
    } else {
      rootsig.bytecode = vs_bytecode_.data();
      rootsig.bytecode_length = vs_bytecode_.size();
    }
    rootsig.next = &data_ia_layout;

    Sha1HashState args_hash;
    bool cacheable = HashCompileArguments(args_hash, &rootsig, "vs");
    Sha1Digest args_digest = cacheable ? args_hash.final() : Sha1Digest{};
    std::string func_name = cacheable ? MakeD3D12FunctionName("vs", vs_sha1_, args_digest) : std::string("vs_main");

    if (cacheable) {
      if (auto cached_fn = device_->LookupCachedFunction(vs_sha1_, args_digest)) {
        vs_func_ = std::move(cached_fn);
        return;
      }
    }

    WMT::Error err;
    WMT::Reference<WMT::DispatchData> vs_data;
    if (cacheable) {
      vs_data = LoadCachedShaderByDigest(vs_sha1_, args_digest);
    }
    if (vs_data) {
      auto vs_lib = metal.newLibrary(vs_data, err);
      vs_func_ = vs_lib ? vs_lib.newFunction(func_name.c_str()) : WMT::Reference<WMT::Function>{};
      if (vs_func_) {
        if (cacheable)
          device_->StoreCachedFunction(vs_sha1_, args_digest, vs_func_);
        return;
      }
    }

    SM50Shader shader_vs;
    D3D12_SHADER_BYTECODE bc{vs_bytecode_.data(), vs_bytecode_.size()};
    if (FAILED(InitializeShader(bc, &shader_vs, &ref_vs)))
      return;

    DumpShader("vs", vs_bytecode_.data(), vs_bytecode_.size(), rootsig.bytecode, rootsig.bytecode_length);

    SM50ShaderBitcode vs_bitcode;
    SM50Error sm50_err;
    auto t0 = std::chrono::steady_clock::now();
    if (SM50Compile(
            shader_vs, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&rootsig, func_name.c_str(), &vs_bitcode, &sm50_err
        )) {
      ERR("Failed to compile vs shader: ", SM50GetErrorMessageString(sm50_err));
      DumpFailedShader("vs", vs_bytecode_.data(), vs_bytecode_.size(), rootsig.bytecode, rootsig.bytecode_length);
      return;
    }
    auto us = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
                  .count();
    PipelineStats::getInstance().recordAirconv(us);

    SM50_COMPILED_BITCODE vs_bitcode_compiled;
    SM50GetCompiledBitcode(vs_bitcode, &vs_bitcode_compiled);
    vs_data = WMT::MakeDispatchData(vs_bitcode_compiled.Data, vs_bitcode_compiled.Size);
    if (cacheable)
      StoreCachedShaderByDigest(vs_sha1_, args_digest, vs_data);

    WMT::Error lib_err;
    auto vs_lib = metal.newLibrary(vs_data, lib_err);
    vs_func_ = vs_lib ? vs_lib.newFunction(func_name.c_str()) : WMT::Reference<WMT::Function>{};
    if (vs_func_ && cacheable)
      device_->StoreCachedFunction(vs_sha1_, args_digest, vs_func_);
  }

  void
  CompilePixelStage() {
    if (!has_ps_)
      return;
    auto pool = WMT::MakeAutoreleasePool();
    auto metal = device_->GetMTLDevice();

    SM50_SHADER_COMMON_DATA common{};
    common.flags = {};
    common.type = SM50_SHADER_COMMON;
    common.metal_version = SM50_SHADER_METAL_310;
    common.next = nullptr;

    SM50_SHADER_PSO_PIXEL_SHADER_DATA data_ps{};
    data_ps.dual_source_blending = dual_source_blending_;
    data_ps.disable_depth_output = false;
    data_ps.unorm_output_reg_mask = 0;
    data_ps.sample_mask = sample_mask_;
    data_ps.type = SM50_SHADER_PSO_PIXEL_SHADER;
    data_ps.next = &common;

    std::memset(data_ps.pixel_formats, 0, sizeof(data_ps.pixel_formats));
    for (unsigned i = 0; i < num_rtvs_; i++) {
      data_ps.pixel_formats[i] = ORIGINAL_FORMAT(info_.colors[i].pixel_format);
    }

    SM50_SHADER_ROOT_SIGNATURE_DATA rootsig{};
    rootsig.type = SM50_SHADER_ROOT_SIGNATURE;
    if (root_signature_) {
      rootsig.bytecode_length = root_signature_->GetBlob(&rootsig.bytecode);
    } else {
      rootsig.bytecode = ps_bytecode_.data();
      rootsig.bytecode_length = ps_bytecode_.size();
    }
    rootsig.next = &data_ps;

    Sha1HashState args_hash;
    bool cacheable = HashCompileArguments(args_hash, &rootsig, "ps");
    Sha1Digest args_digest = cacheable ? args_hash.final() : Sha1Digest{};
    std::string ps_name = cacheable ? MakeD3D12FunctionName("ps", ps_sha1_, args_digest)
                                    : ("ps_main" + ps_sha1_.string().substr(0, 8));

    bool have_refl = device_->TryGetCachedReflection(ps_sha1_, ref_ps);

    if (cacheable && have_refl) {
      if (auto cached_fn = device_->LookupCachedFunction(ps_sha1_, args_digest)) {
        ps_func_ = std::move(cached_fn);
        return;
      }
    }

    WMT::Reference<WMT::DispatchData> ps_data;
    if (cacheable) {
      ps_data = LoadCachedShaderByDigest(ps_sha1_, args_digest);
    }

    SM50Shader shader_ps;
    auto ensureShaderInit = [&]() -> bool {
      if (shader_ps)
        return true;
      D3D12_SHADER_BYTECODE bc{ps_bytecode_.data(), ps_bytecode_.size()};
      if (FAILED(InitializeShader(bc, &shader_ps, &ref_ps)))
        return false;
      device_->StoreCachedReflection(ps_sha1_, ref_ps);
      have_refl = true;
      return true;
    };

    if (!have_refl && !ensureShaderInit())
      return;

    if (ps_data) {
      WMT::Error err;
      auto ps_lib = metal.newLibrary(ps_data, err);
      ps_func_ = ps_lib ? ps_lib.newFunction(ps_name.c_str()) : WMT::Reference<WMT::Function>{};
      if (ps_func_) {
        if (cacheable)
          device_->StoreCachedFunction(ps_sha1_, args_digest, ps_func_);
        return;
      }
    }

    if (!ensureShaderInit())
      return;

    DumpShader("ps", ps_bytecode_.data(), ps_bytecode_.size(), rootsig.bytecode, rootsig.bytecode_length);

    SM50ShaderBitcode ps_bitcode;
    SM50Error sm50_err;
    auto t0 = std::chrono::steady_clock::now();
    if (SM50Compile(
            shader_ps, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&rootsig, ps_name.c_str(), &ps_bitcode, &sm50_err
        )) {
      ERR("Failed to compile ps shader: ", SM50GetErrorMessageString(sm50_err));
      DumpFailedShader("ps", ps_bytecode_.data(), ps_bytecode_.size(), rootsig.bytecode, rootsig.bytecode_length);
      return;
    }
    auto us = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
                  .count();
    PipelineStats::getInstance().recordAirconv(us);

    SM50_COMPILED_BITCODE ps_bitcode_compiled;
    SM50GetCompiledBitcode(ps_bitcode, &ps_bitcode_compiled);
    ps_data = WMT::MakeDispatchData(ps_bitcode_compiled.Data, ps_bitcode_compiled.Size);
    if (cacheable)
      StoreCachedShaderByDigest(ps_sha1_, args_digest, ps_data);

    WMT::Error lib_err;
    auto ps_lib = metal.newLibrary(ps_data, lib_err);
    ps_func_ = ps_lib ? ps_lib.newFunction(ps_name.c_str()) : WMT::Reference<WMT::Function>{};
    if (ps_func_ && cacheable)
      device_->StoreCachedFunction(ps_sha1_, args_digest, ps_func_);
  }

  D3D12PipelineWork *
  RunPipelineWork() override {
    if (!vs_task_.GetIsDone())
      return &vs_task_;
    if (has_ps_ && !ps_task_.GetIsDone())
      return &ps_task_;

    auto pool = WMT::MakeAutoreleasePool();
    if (vs_func_ && (!has_ps_ || ps_func_)) {
      info_.alpha_to_coverage_enabled = alpha_to_coverage_requested_ && !ref_ps.PixelShader.HasCoverageOutput;
      info_.vertex_function = vs_func_.handle;
      info_.fragment_function = ps_func_.handle;

      WMT::Error err;
      pso = device_->GetBinaryArchive().createRenderPipeline(device_->GetMTLDevice(), info_, err);
      if (!pso) {
        ERR("Failed to create PSO: ", err.description().getUTF8String());
      }
    }

    // Release temporary compilation buffers once Metal PSO compilation completes.
    vs_bytecode_.clear();
    vs_bytecode_.shrink_to_fit();
    ps_bytecode_.clear();
    ps_bytecode_.shrink_to_fit();
    ia_elements_.clear();
    ia_elements_.shrink_to_fit();
    root_signature_ = nullptr;
    vs_func_ = {};
    ps_func_ = {};

    return this;
  }

  bool
  GetIsDone() override {
    return ready_.load(std::memory_order_acquire);
  }

  void
  SetIsDone(bool state) override {
    ready_.store(state, std::memory_order_release);
    ready_.notify_all();
    if (state && async_submitted_) {
      ReleasePrivate();
    }
  }

  bool
  IsReady() const override {
    return ready_.load(std::memory_order_acquire);
  }

  WMT::RenderPipelineState
  TryGetPSO() override {
    if (ready_.load(std::memory_order_acquire))
      return pso;
    return {};
  }

  WMT::RenderPipelineState
  WaitAndGetPSO() override {
    if (!ready_.load(std::memory_order_acquire)) {
      auto t0 = std::chrono::steady_clock::now();
      ready_.wait(false, std::memory_order_acquire);
      auto us = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
                    .count();
      PipelineStats::getInstance().recordStall(us);
    }
    return pso;
  }

  virtual HRESULT
  Initialize(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc) {
    DebugPSHash = ShaderHash(pDesc->PS.pShaderBytecode, pDesc->PS.BytecodeLength);
    DebugSkip = IsShaderSkipped(pDesc->PS.pShaderBytecode, pDesc->PS.BytecodeLength) ||
                IsShaderSkipped(pDesc->VS.pShaderBytecode, pDesc->VS.BytecodeLength);
    if (pDesc->StreamOutput.NumEntries) {
      ERR("CreatePipelineState: SO not supported");
      return E_NOTIMPL;
    }

    if (pDesc->GS.pShaderBytecode) {
      ERR("CreatePipelineState: GS not supported");
      return E_NOTIMPL;
    }

    if (pDesc->HS.pShaderBytecode || pDesc->DS.pShaderBytecode) {
      ERR("CreatePipelineState: Tess not supported");
      return E_NOTIMPL;
    }

    if (!pDesc->VS.pShaderBytecode || pDesc->VS.BytecodeLength == 0) {
      ERR("no vertex shader");
      return E_INVALIDARG;
    }

    HRESULT hr;

    // Validate input layout and compute slot_mask synchronously (lightweight ISGN parse).
    ia_elements_.resize(pDesc->InputLayout.NumElements);
    uint32_t num_ia_elements = 0;
    if (FAILED(
            hr = ExtractMTLInputLayoutElements(
                device_, pDesc->VS.pShaderBytecode, pDesc->InputLayout.pInputElementDescs,
                pDesc->InputLayout.NumElements, ia_elements_.data(), &num_ia_elements
            )
        ))
      return hr;
    ia_elements_.resize(num_ia_elements);
    slot_mask = 0;
    for (auto &element : ia_elements_) {
      slot_mask |= (1u << element.slot);
    }

    WMT::InitializeRenderPipelineInfo(info_);
    dual_source_blending_ = false;
    if (FAILED(hr = InitializePSO(pDesc, info_, dual_source_blending_)))
      return hr;

    alpha_to_coverage_requested_ = pDesc->BlendState.AlphaToCoverageEnable != FALSE;
    sample_mask_ = pDesc->SampleMask;
    num_rtvs_ = pDesc->NumRenderTargets;

    // DSSO (cached) and rasterizer state.
    InitializeDSSO(pDesc);
    InitializeRasterizerState(pDesc);

    vs_bytecode_.assign(
        static_cast<const uint8_t *>(pDesc->VS.pShaderBytecode),
        static_cast<const uint8_t *>(pDesc->VS.pShaderBytecode) + pDesc->VS.BytecodeLength
    );
    vs_sha1_ = Sha1HashState::compute(vs_bytecode_.data(), vs_bytecode_.size());

    if (pDesc->PS.pShaderBytecode && pDesc->PS.BytecodeLength > 0) {
      has_ps_ = true;
      ps_bytecode_.assign(
          static_cast<const uint8_t *>(pDesc->PS.pShaderBytecode),
          static_cast<const uint8_t *>(pDesc->PS.pShaderBytecode) + pDesc->PS.BytecodeLength
      );
      ps_sha1_ = Sha1HashState::compute(ps_bytecode_.data(), ps_bytecode_.size());
    }

    if (pDesc->pRootSignature) {
      root_signature_ = static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature);
    }

    static const bool sync_pso = env::getEnvVar("DXMT_SYNC_PSO") == "1";
    if (sync_pso) {
      CompileVertexStage();
      vs_task_.SetIsDone(true);
      if (has_ps_) {
        CompilePixelStage();
        ps_task_.SetIsDone(true);
      }
      RunPipelineWork();
      ready_.store(true, std::memory_order_release);
      return pso ? S_OK : E_FAIL;
    }

    async_submitted_ = true;
    AddRefPrivate();
    device_->SubmitPipelineWork(&vs_task_);
    if (has_ps_) {
      device_->SubmitPipelineWork(&ps_task_);
    } else {
      ps_task_.SetIsDone(true);
    }
    device_->SubmitPipelineWork(this);

    return S_OK;
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12PipelineState)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D12PipelineState), riid)) {
      WARN("D3D12GraphicsPipelineState: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }

  virtual HRESULT STDMETHODCALLTYPE
  GetCachedBlob(ID3DBlob **blob) {
    if (!blob)
      return E_POINTER;
    struct GraphicsCachedBlob {
      uint32_t magic;
      uint32_t version;
      Sha1Digest vs;
      Sha1Digest ps;
    };
    ID3D10Blob *out = nullptr;
    HRESULT hr = CreateBlobFromMalloc(sizeof(GraphicsCachedBlob), &out);
    if (FAILED(hr))
      return hr;
    auto *payload = static_cast<GraphicsCachedBlob *>(out->GetBufferPointer());
    payload->magic = 0x474D4750u; // 'GMGP'
    payload->version = 1u;
    payload->vs = vs_sha1_;
    payload->ps = ps_sha1_;
    *blob = out;
    return S_OK;
  }

  virtual WMT::DepthStencilState
  GetDepthStencilState(UINT DSVPlanar, UINT DSVReadonlyFlags) {
    if (!DSVPlanar)
      return device_->default_depth_stencil_state;

    if (DSVPlanar == 1) {
      if (DSVReadonlyFlags & 1)
        return dsso_readonly_no_stencil;
      else
        return dsso_no_stencil;
    }

    assert(DSVPlanar == 3);

    switch (DSVReadonlyFlags) {
    case 3:
      return dsso_readonly;
    case 2:
      return dsso_stencil_readonly;
    case 1:
      return dsso_depth_readonly;
    default:
      return dsso;
    }
  }
};

HRESULT
CreateGraphicsPipelineState(
    MTLD3D12Device *pDevice, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *pDesc, REFIID riid, void **ppPipelineState
) {
  InitReturnPtr(ppPipelineState);
  auto pso = Com(new MTLD3D12GraphicsPipelineStateImpl(pDevice));
  HRESULT hr = pso->Initialize(pDesc);
  if (FAILED(hr))
    return hr;
  return pso->QueryInterface(riid, ppPipelineState);
};

} // namespace dxmt
