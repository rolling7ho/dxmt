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

#include "Metal.hpp"
#include "com/com_pointer.hpp"
#include "d3d12_device.hpp"
#include "d3d12_pageable.hpp"
#include "d3d12_pipeline.hpp"
#include "dxmt_pipeline_stats.hpp"
#include "../d3d10/d3d10_blob.hpp"
#include "log/log.hpp"
#include <atomic>
#include <chrono>
#include <vector>

namespace dxmt {

class MTLD3D12ComputePipelineStateImpl : public MTLD3D12Pageable<MTLD3D12ComputePipelineState>,
                                         public D3D12PipelineWork {

  MTL_SHADER_REFLECTION ref_cs{};
  std::vector<uint8_t> cs_bytecode_;
  Com<MTLD3D12RootSignature, false> root_signature_;
  Sha1Digest cs_sha1_{};
  std::atomic_bool ready_{false};
  std::atomic_bool tgsize_ready_{false};
  bool async_submitted_ = false;

public:
  MTLD3D12ComputePipelineStateImpl(MTLD3D12Device *pDevice) :
      MTLD3D12Pageable<MTLD3D12ComputePipelineState>(pDevice) {
    IsComputePipelineState = 1;
    threadgroup_size = {0, 0, 0};
  }

  D3D12PipelineWork *
  RunPipelineWork() override {
    auto pool = WMT::MakeAutoreleasePool();
    auto metal = device_->GetMTLDevice();

    SM50_SHADER_ROOT_SIGNATURE_DATA rootsig{};
    rootsig.type = SM50_SHADER_ROOT_SIGNATURE;
    if (root_signature_) {
      rootsig.bytecode_length = root_signature_->GetBlob(&rootsig.bytecode);
    } else {
      rootsig.bytecode = cs_bytecode_.data();
      rootsig.bytecode_length = cs_bytecode_.size();
    }
    rootsig.next = nullptr;

    SM50_SHADER_COMMON_DATA common{};
    common.flags = {};
    common.type = SM50_SHADER_COMMON;
    common.metal_version = SM50_SHADER_METAL_310;
    common.next = &rootsig;

    Sha1HashState args_hash;
    bool cacheable = HashCompileArguments(args_hash, &common, "cs");
    Sha1Digest args_digest = cacheable ? args_hash.final() : Sha1Digest{};
    std::string func_name = cacheable ? MakeD3D12FunctionName("cs", cs_sha1_, args_digest) : std::string("cs_main");

    bool have_refl = tgsize_ready_.load(std::memory_order_acquire);
    if (!have_refl) {
      have_refl = device_->TryGetCachedReflection(cs_sha1_, ref_cs);
      if (have_refl) {
        threadgroup_size = {ref_cs.ThreadgroupSize[0], ref_cs.ThreadgroupSize[1], ref_cs.ThreadgroupSize[2]};
        tgsize_ready_.store(true, std::memory_order_release);
        tgsize_ready_.notify_all();
      }
    }

    WMT::Reference<WMT::Function> cs_func;
    if (cacheable && have_refl) {
      cs_func = device_->LookupCachedFunction(cs_sha1_, args_digest);
    }

    SM50Shader shader_cs;
    auto ensureShaderInit = [&]() -> bool {
      if (shader_cs)
        return true;
      D3D12_SHADER_BYTECODE bc{cs_bytecode_.data(), cs_bytecode_.size()};
      if (FAILED(InitializeShader(bc, &shader_cs, &ref_cs)))
        return false;
      threadgroup_size = {ref_cs.ThreadgroupSize[0], ref_cs.ThreadgroupSize[1], ref_cs.ThreadgroupSize[2]};
      tgsize_ready_.store(true, std::memory_order_release);
      tgsize_ready_.notify_all();
      device_->StoreCachedReflection(cs_sha1_, ref_cs);
      have_refl = true;
      return true;
    };

    if (!cs_func) {
      if (!have_refl && !ensureShaderInit()) {
        tgsize_ready_.store(true, std::memory_order_release);
        tgsize_ready_.notify_all();
        goto cleanup;
      }

      WMT::Reference<WMT::DispatchData> cs_data;
      if (cacheable)
        cs_data = LoadCachedShaderByDigest(cs_sha1_, args_digest);

      if (cs_data) {
        WMT::Error err;
        auto cs_lib = metal.newLibrary(cs_data, err);
        cs_func = cs_lib ? cs_lib.newFunction(func_name.c_str()) : WMT::Reference<WMT::Function>{};
        if (cs_func && cacheable)
          device_->StoreCachedFunction(cs_sha1_, args_digest, cs_func);
      }

      if (!cs_func) {
        if (!ensureShaderInit())
          goto cleanup;

        DumpShader("cs", cs_bytecode_.data(), cs_bytecode_.size(), rootsig.bytecode, rootsig.bytecode_length);

        SM50ShaderBitcode cs_bitcode;
        SM50Error sm50_err;
        auto t0 = std::chrono::steady_clock::now();
        if (SM50Compile(
                shader_cs, (SM50_SHADER_COMPILATION_ARGUMENT_DATA *)&common, func_name.c_str(), &cs_bitcode, &sm50_err
            )) {
          ERR("Failed to compile cs shader: ", SM50GetErrorMessageString(sm50_err));
          DumpFailedShader("cs", cs_bytecode_.data(), cs_bytecode_.size(), rootsig.bytecode, rootsig.bytecode_length);
          goto cleanup;
        }
        auto us = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
                      .count();
        PipelineStats::getInstance().recordAirconv(us);

        SM50_COMPILED_BITCODE cs_bitcode_compiled;
        SM50GetCompiledBitcode(cs_bitcode, &cs_bitcode_compiled);
        cs_data = WMT::MakeDispatchData(cs_bitcode_compiled.Data, cs_bitcode_compiled.Size);
        if (cacheable)
          StoreCachedShaderByDigest(cs_sha1_, args_digest, cs_data);

        WMT::Error lib_err;
        auto cs_lib = metal.newLibrary(cs_data, lib_err);
        cs_func = cs_lib ? cs_lib.newFunction(func_name.c_str()) : WMT::Reference<WMT::Function>{};
        if (cs_func && cacheable)
          device_->StoreCachedFunction(cs_sha1_, args_digest, cs_func);
      }
    }

    if (cs_func) {
      WMTComputePipelineInfo info;
      WMT::InitializeComputePipelineInfo(info);
      info.compute_function = cs_func;
      info.support_indirect_command_buffers = true;

      WMT::Error err;
      pso = device_->GetBinaryArchive().createComputePipeline(metal, info, err);
      if (!pso) {
        ERR("Failed to create compute PSO: ", err.description().getUTF8String());
      }
    }

  cleanup:
    cs_bytecode_.clear();
    cs_bytecode_.shrink_to_fit();
    root_signature_ = nullptr;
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

  WMT::ComputePipelineState
  TryGetPSO() override {
    if (ready_.load(std::memory_order_acquire))
      return pso;
    return {};
  }

  WMT::ComputePipelineState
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

  WMTSize
  WaitAndGetThreadgroupSize() override {
    if (!tgsize_ready_.load(std::memory_order_acquire)) {
      tgsize_ready_.wait(false, std::memory_order_acquire);
    }
    return threadgroup_size;
  }

  HRESULT
  Initialize(const D3D12_COMPUTE_PIPELINE_STATE_DESC *pDesc) {
    if (!pDesc->CS.pShaderBytecode || pDesc->CS.BytecodeLength == 0)
      return E_INVALIDARG;

    DebugSkip = IsShaderSkipped(pDesc->CS.pShaderBytecode, pDesc->CS.BytecodeLength);

    cs_bytecode_.assign(
        static_cast<const uint8_t *>(pDesc->CS.pShaderBytecode),
        static_cast<const uint8_t *>(pDesc->CS.pShaderBytecode) + pDesc->CS.BytecodeLength
    );
    cs_sha1_ = Sha1HashState::compute(cs_bytecode_.data(), cs_bytecode_.size());

    if (pDesc->pRootSignature) {
      root_signature_ = static_cast<MTLD3D12RootSignature *>(pDesc->pRootSignature);
    }

    if (device_->TryGetCachedReflection(cs_sha1_, ref_cs)) {
      threadgroup_size = {ref_cs.ThreadgroupSize[0], ref_cs.ThreadgroupSize[1], ref_cs.ThreadgroupSize[2]};
      tgsize_ready_.store(true, std::memory_order_release);
    }

    static const bool sync_pso = env::getEnvVar("DXMT_SYNC_PSO") == "1";
    if (sync_pso) {
      RunPipelineWork();
      ready_.store(true, std::memory_order_release);
      return pso ? S_OK : E_FAIL;
    }

    async_submitted_ = true;
    AddRefPrivate();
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
      WARN("D3D12ComputePipelineState: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }

  virtual HRESULT STDMETHODCALLTYPE
  GetCachedBlob(ID3DBlob **blob) {
    if (!blob)
      return E_POINTER;
    struct ComputeCachedBlob {
      uint32_t magic;
      uint32_t version;
      Sha1Digest cs;
    };
    ID3D10Blob *out = nullptr;
    HRESULT hr = CreateBlobFromMalloc(sizeof(ComputeCachedBlob), &out);
    if (FAILED(hr))
      return hr;
    auto *payload = static_cast<ComputeCachedBlob *>(out->GetBufferPointer());
    payload->magic = 0x474D4350u; // 'GMCP'
    payload->version = 1u;
    payload->cs = cs_sha1_;
    *blob = out;
    return S_OK;
  }
};

HRESULT
CreateComputePipelineState(
    MTLD3D12Device *pDevice, const D3D12_COMPUTE_PIPELINE_STATE_DESC *pDesc, REFIID riid, void **ppPipelineState
) {
  auto pso = Com(new MTLD3D12ComputePipelineStateImpl(pDevice));
  HRESULT hr = pso->Initialize(pDesc);
  if (FAILED(hr))
    return hr;
  return pso->QueryInterface(riid, ppPipelineState);
};

} // namespace dxmt
