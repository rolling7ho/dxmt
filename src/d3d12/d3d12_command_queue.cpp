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

#include "com/com_guid.hpp"
#include "com/com_pointer.hpp"
#include "d3d12_device.hpp"
#include "d3d12_pageable.hpp"
#include "dxgi_interfaces.h"
#include "dxmt_pipeline_stats.hpp"
#include "log/log.hpp"
#include "util_env.hpp"
#include <atomic>
#include "d3d10_1.h"
#include "d3d11_4.h"

namespace dxmt {

constexpr auto kCommandQueueSize = 32u;

const GUID kD3D12CommandQueueDownlevelUUID = {
    0x38a8c5ef, 0x7ccb, 0x4e81, {0x91, 0x4f, 0xa6, 0xe9, 0xd0, 0x72, 0xc4, 0x94}
};

class MTLD3D12CommandQueueImpl : public MTLD3D12Pageable<MTLD3D12CommandQueue, IMTLSwapChainFactory> {

  D3D12_COMMAND_QUEUE_DESC desc_;

  WMT::Reference<WMT::CommandQueue> queue_;
  WMT::Reference<WMT::Fence> fence_;

  std::atomic_uint64_t inflight_cmdbuf_seq_ = 1;
  std::atomic_uint64_t inflight_cmdbuf_count_ = 0;
  std::atomic_uint64_t inflight_cmdbuf_stop_ = 0;

  struct InflightCommandBuffer {
    WMT::Reference<WMT::CommandBuffer> cmdbuf{};
    HANDLE semaphore{};
  };

  std::array<InflightCommandBuffer, kCommandQueueSize> inflight_cmdbuf_pool_;
  dxmt::thread inflight_cmdbuf_wait_thread_;

  dxmt::mutex mutex_commit_;

  void
  CommandBufferWaitingThread() {
    env::setThreadName("dxmt-cmdbuf-waiting-thread");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

    uint64_t internal_seq = 1;
    for (;;) {
      inflight_cmdbuf_seq_.wait(internal_seq, std::memory_order_acquire);
      if (inflight_cmdbuf_stop_.load() == internal_seq)
        break;
      auto &inflight = inflight_cmdbuf_pool_[internal_seq % kCommandQueueSize];

      if (inflight.cmdbuf.status() <= WMTCommandBufferStatusScheduled)
        inflight.cmdbuf.waitUntilCompleted();
      if (inflight.cmdbuf.status() == WMTCommandBufferStatusError)
        ERR("Device error: ", inflight.cmdbuf.error().description().getUTF8String());

      if (inflight.semaphore)
        ReleaseSemaphore(inflight.semaphore, 1, nullptr);

      inflight = {};

      inflight_cmdbuf_count_.fetch_sub(1, std::memory_order_release);
      inflight_cmdbuf_count_.notify_one();

      internal_seq++;
    }
  };

  struct CommittingScope {
    MTLD3D12CommandQueueImpl *queue;
    std::lock_guard<dxmt::mutex> lock;
    uint64_t seq;
    InflightCommandBuffer *inflight;
    WMT::Reference<WMT::Object> pool;

    CommittingScope(MTLD3D12CommandQueueImpl *queue) :
        queue(queue),
        lock(queue->mutex_commit_),
        pool(WMT::MakeAutoreleasePool()) {
      AcquireNextSlot();
    };

    void
    AcquireNextSlot() {
      while (true) {
        auto cur = queue->inflight_cmdbuf_count_.load(std::memory_order_acquire);
        if (cur < kCommandQueueSize)
          break;
        queue->inflight_cmdbuf_count_.wait(cur, std::memory_order_acquire);
      }
      seq = queue->inflight_cmdbuf_seq_.load(std::memory_order_relaxed);
      inflight = &queue->inflight_cmdbuf_pool_[seq % kCommandQueueSize];
      inflight->cmdbuf = queue->queue_.commandBuffer();
    }

    void
    Commit() {
      inflight->cmdbuf.commit();
      queue->inflight_cmdbuf_count_.fetch_add(1, std::memory_order_release);
      queue->inflight_cmdbuf_seq_.fetch_add(1, std::memory_order_release);
      queue->inflight_cmdbuf_seq_.notify_one();
    }

    // Commits what's encoded so far, so the GPU can start on it, and continues in a new
    // command buffer.
    void
    Rotate() {
      Commit();
      AcquireNextSlot();
    }

    ~CommittingScope() {
      Commit();
    }
  };

  CommittingScope
  StartCommitting() {
    return CommittingScope(this);
  }

public:
  MTLD3D12CommandQueueImpl(MTLD3D12Device *pDevice) :
      MTLD3D12Pageable<MTLD3D12CommandQueue, IMTLSwapChainFactory>(pDevice),
      inflight_cmdbuf_wait_thread_([this]() { this->CommandBufferWaitingThread(); }) {}

  ~MTLD3D12CommandQueueImpl() {
    MTLD3D12CommandQueue *self = this;
    device_->preencode_queue.compare_exchange_strong(self, nullptr);
    std::lock_guard<dxmt::mutex> lock(mutex_commit_);
    inflight_cmdbuf_stop_.store(inflight_cmdbuf_seq_.load(std::memory_order_relaxed), std::memory_order_release);
    inflight_cmdbuf_seq_.fetch_add(1, std::memory_order_release);
    inflight_cmdbuf_seq_.notify_one();
    inflight_cmdbuf_wait_thread_.join();
  }

  HRESULT
  Initialize(const D3D12_COMMAND_QUEUE_DESC *pDesc) {
    // TODO: validate and normalize
    desc_ = *pDesc;
    desc_.NodeMask = 1; // typically 1 GPU only

    auto metal_device = device_->GetMTLDevice();
    // room for command lists encoded at Close but not committed yet
    queue_ = metal_device.newCommandQueue(kCommandQueueSize * 2);
    if (!queue_)
      return E_FAIL;
    queue_.addResidencySet(device_->GetGlobalResidencySet());

    fence_ = metal_device.newFence();

    if (desc_.Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
      MTLD3D12CommandQueue *none = nullptr;
      device_->preencode_queue.compare_exchange_strong(none, this);
    }

    return S_OK;
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12CommandQueue)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (riid == __uuidof(IMTLSwapChainFactory)) {
      *ppvObject = ref_and_cast<IMTLSwapChainFactory>(this);
      return S_OK;
    }

    if (riid == __uuidof(ID3D10Device) || riid == __uuidof(ID3D10Device1))
      return E_NOINTERFACE;

    if (riid == __uuidof(ID3D11Device) || riid == __uuidof(ID3D11Device1) || riid == __uuidof(ID3D11Device2) ||
        riid == __uuidof(ID3D11Device3) || riid == __uuidof(ID3D11Device4) || riid == __uuidof(ID3D11Device5))
      return E_NOINTERFACE;

    if (riid == kD3D12CommandQueueDownlevelUUID)
      return E_NOINTERFACE;

    if (logQueryInterfaceError(__uuidof(ID3D12CommandQueue), riid)) {
      WARN("D3D12CommandQueue: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }

  void STDMETHODCALLTYPE UpdateTileMappings(
      ID3D12Resource *resource, UINT region_count, const D3D12_TILED_RESOURCE_COORDINATE *region_start_coordinates,
      const D3D12_TILE_REGION_SIZE *region_sizes, ID3D12Heap *heap, UINT range_count,
      const D3D12_TILE_RANGE_FLAGS *range_flags, const UINT *heap_range_offsets, const UINT *range_tile_counts,
      D3D12_TILE_MAPPING_FLAGS flags
  ) {
    IMPLEMENT_ME
  };

  void STDMETHODCALLTYPE CopyTileMappings(
      ID3D12Resource *dst_resource, const D3D12_TILED_RESOURCE_COORDINATE *dst_region_start_coordinate,
      ID3D12Resource *src_resource, const D3D12_TILED_RESOURCE_COORDINATE *src_region_start_coordinate,
      const D3D12_TILE_REGION_SIZE *region_size, D3D12_TILE_MAPPING_FLAGS flags
  ) {
    IMPLEMENT_ME
  };

  struct PassBatchBuilder {
    small_vector<WMTPassBatchItem, 32> items;
    small_vector<WMTRenderPassInfo, 16> render_infos;
    small_vector<WMTFenceOp, 64> fence_ops;

    void
    Clear() {
      items.clear();
      render_infos.clear();
      fence_ops.clear();
    }

    bool
    Empty() const {
      return items.empty();
    }
  };

  void
  AppendEncoderToBatch(EncoderData *current, PassBatchBuilder &builder) {
    switch (current->type) {
    case EncoderType::Null:
      break;
    case EncoderType::Clear: {
      auto data = static_cast<ClearEncoderData *>(current);
      auto &info = builder.render_infos.emplace_back();
      WMT::InitializeRenderPassInfo(info);
      if (data->clear_dsv) {
        if (data->clear_dsv & 1) {
          info.depth.clear_depth = data->depth_stencil.first;
          info.depth.texture = data->attachment.texture();
          info.depth.load_action = WMTLoadActionClear;
          info.depth.store_action = WMTStoreActionStore;
          info.depth.depth_plane = data->depth_plane;
        }
        if (data->clear_dsv & 2) {
          info.stencil.clear_stencil = data->depth_stencil.second;
          info.stencil.texture = data->attachment.texture();
          info.stencil.load_action = WMTLoadActionClear;
          info.stencil.store_action = WMTStoreActionStore;
          info.stencil.depth_plane = data->depth_plane;
        }
        info.render_target_width = data->width;
        info.render_target_height = data->height;
      } else {
        info.colors[0].clear_color = data->color;
        info.colors[0].texture = data->attachment.texture();
        info.colors[0].load_action = WMTLoadActionClear;
        info.colors[0].store_action = WMTStoreActionStore;
        info.colors[0].depth_plane = data->depth_plane;
      }
      info.render_target_array_length = data->array_length;

      size_t wait_idx = builder.fence_ops.size();
      builder.fence_ops.push_back({fence_.handle, WMTRenderStageFragment});
      size_t update_idx = builder.fence_ops.size();
      builder.fence_ops.push_back({fence_.handle, WMTRenderStageFragment});

      WMTPassBatchItem item{};
      item.type = WMTPassBatchTypeRender;
      item.label_id = WMTPassLabelClear;
      item.wait_fence_count = 1;
      item.update_fence_count = 1;
      // Store indices temporarily in raw pointer fields; patched to pointers before encodePasses.
      item.wait_fences.set((const void *)(uintptr_t)wait_idx);
      item.update_fences.set((const void *)(uintptr_t)update_idx);
      item.u.render.render_pass_info.set((const void *)(uintptr_t)(builder.render_infos.size() - 1));
      item.u.render.cmd_head.set(nullptr);
      builder.items.push_back(item);
      break;
    }
    case EncoderType::Render: {
      auto data = static_cast<RenderEncoderData *>(current);
      auto &render_pass_info = builder.render_infos.emplace_back();
      WMT::InitializeRenderPassInfo(render_pass_info);
      for (unsigned i = 0; i < std::size(render_pass_info.colors); i++) {
        auto &color_data = data->colors[i];
        if (!color_data.attachment)
          continue;
        auto &color_info = render_pass_info.colors[i];
        color_info.texture = color_data.attachment.texture();
        color_info.load_action = color_data.load_action;
        color_info.store_action = color_data.store_action;
        color_info.level = color_data.level;
        color_info.slice = color_data.slice;
        color_info.depth_plane = color_data.depth_plane;
        color_info.clear_color = color_data.clear_color;
        color_info.resolve_texture = color_data.resolve_attachment.texture();
        color_info.resolve_level = color_data.resolve_level;
        color_info.resolve_slice = color_data.resolve_slice;
        color_info.resolve_depth_plane = color_data.resolve_depth_plane;
      }
      if (data->depth.attachment) {
        auto &depth_info = render_pass_info.depth;
        auto &depth_data = data->depth;
        depth_info.texture = depth_data.attachment.texture();
        depth_info.load_action = depth_data.load_action;
        depth_info.store_action = depth_data.store_action;
        depth_info.level = depth_data.level;
        depth_info.slice = depth_data.slice;
        depth_info.depth_plane = depth_data.depth_plane;
        depth_info.clear_depth = depth_data.clear_depth;
      }
      if (data->stencil.attachment) {
        auto &stencil_info = render_pass_info.stencil;
        auto &stencil_data = data->stencil;
        stencil_info.texture = stencil_data.attachment.texture();
        stencil_info.load_action = stencil_data.load_action;
        stencil_info.store_action = stencil_data.store_action;
        stencil_info.level = stencil_data.level;
        stencil_info.slice = stencil_data.slice;
        stencil_info.depth_plane = stencil_data.depth_plane;
        stencil_info.clear_stencil = stencil_data.clear_stencil;
      }
      render_pass_info.default_raster_sample_count = data->default_raster_sample_count;
      render_pass_info.render_target_array_length = data->render_target_array_length;
      render_pass_info.render_target_width = data->render_target_width;
      render_pass_info.render_target_height = data->render_target_height;

      static const bool async_pso = env::getEnvVar("DXMT_ASYNC_PSO") == "1";
      for (auto *fixup = data->pso_fixups; fixup; fixup = fixup->next) {
        if (fixup->cmd->pso == NULL_OBJECT_HANDLE) {
          if (async_pso) {
            auto ready_pso = fixup->pso->TryGetPSO();
            fixup->cmd->pso = ready_pso;
            if (!ready_pso)
              PipelineStats::getInstance().recordAsyncDrawSkipped();
          } else {
            fixup->cmd->pso = fixup->pso->WaitAndGetPSO();
          }
        }
      }

      size_t wait_idx = builder.fence_ops.size();
      builder.fence_ops.push_back({fence_.handle, WMTRenderStageVertex});
      size_t update_idx = builder.fence_ops.size();
      builder.fence_ops.push_back({fence_.handle, WMTRenderStageFragment});

      WMTPassBatchItem item{};
      item.type = WMTPassBatchTypeRender;
      item.label_id = WMTPassLabelNone;
      item.wait_fence_count = 1;
      item.update_fence_count = 1;
      item.wait_fences.set((const void *)(uintptr_t)wait_idx);
      item.update_fences.set((const void *)(uintptr_t)update_idx);
      item.u.render.render_pass_info.set((const void *)(uintptr_t)(builder.render_infos.size() - 1));
      item.u.render.cmd_head.set(&data->cmd_head);
      builder.items.push_back(item);
      break;
    }
    case EncoderType::Blit: {
      auto data = static_cast<BlitEncoderData *>(current);
      size_t wait_idx = builder.fence_ops.size();
      builder.fence_ops.push_back({fence_.handle, 0});
      size_t update_idx = builder.fence_ops.size();
      builder.fence_ops.push_back({fence_.handle, 0});

      WMTPassBatchItem item{};
      item.type = WMTPassBatchTypeBlit;
      item.label_id = WMTPassLabelNone;
      item.wait_fence_count = 1;
      item.update_fence_count = 1;
      item.wait_fences.set((const void *)(uintptr_t)wait_idx);
      item.update_fences.set((const void *)(uintptr_t)update_idx);
      item.u.blit.cmd_head.set(&data->cmd_head);
      builder.items.push_back(item);
      break;
    }
    case EncoderType::Compute: {
      auto data = static_cast<ComputeEncoderData *>(current);
      for (auto *fixup = data->pso_fixups; fixup; fixup = fixup->next) {
        if (fixup->cmd->pso == NULL_OBJECT_HANDLE) {
          fixup->cmd->pso = fixup->pso->WaitAndGetPSO();
          fixup->cmd->threadgroup_size = fixup->pso->threadgroup_size;
        }
      }
      size_t wait_idx = builder.fence_ops.size();
      builder.fence_ops.push_back({fence_.handle, 0});
      size_t update_idx = builder.fence_ops.size();
      builder.fence_ops.push_back({fence_.handle, 0});

      WMTPassBatchItem item{};
      item.type = WMTPassBatchTypeCompute;
      item.label_id = WMTPassLabelNone;
      item.wait_fence_count = 1;
      item.update_fence_count = 1;
      item.wait_fences.set((const void *)(uintptr_t)wait_idx);
      item.update_fences.set((const void *)(uintptr_t)update_idx);
      item.u.compute.cmd_head.set(&data->cmd_head);
      item.u.compute.concurrent = 0;
      builder.items.push_back(item);
      break;
    }
    case EncoderType::Resolve: {
      auto data = static_cast<ResolveEncoderData *>(current);
      auto &info = builder.render_infos.emplace_back();
      WMT::InitializeRenderPassInfo(info);
      info.colors[0].texture = data->src.texture();
      info.colors[0].load_action = WMTLoadActionLoad;
      info.colors[0].store_action = WMTStoreActionStoreAndMultisampleResolve;
      info.colors[0].resolve_texture = data->dst.texture();

      size_t wait_idx = builder.fence_ops.size();
      builder.fence_ops.push_back({fence_.handle, WMTRenderStageFragment});
      size_t update_idx = builder.fence_ops.size();
      builder.fence_ops.push_back({fence_.handle, WMTRenderStageFragment});

      WMTPassBatchItem item{};
      item.type = WMTPassBatchTypeRender;
      item.label_id = WMTPassLabelResolve;
      item.wait_fence_count = 1;
      item.update_fence_count = 1;
      item.wait_fences.set((const void *)(uintptr_t)wait_idx);
      item.update_fences.set((const void *)(uintptr_t)update_idx);
      item.u.render.render_pass_info.set((const void *)(uintptr_t)(builder.render_infos.size() - 1));
      item.u.render.cmd_head.set(nullptr);
      builder.items.push_back(item);
      break;
    }
    case EncoderType::TemporalUpscale: {
      auto data = static_cast<TemporalUpscaleEncoderData *>(current);
      size_t wait_idx = builder.fence_ops.size();
      builder.fence_ops.push_back({fence_.handle, 0});
      size_t update_idx = builder.fence_ops.size();
      builder.fence_ops.push_back({fence_.handle, 0});

      WMTPassBatchItem item{};
      item.type = WMTPassBatchTypeTemporalScale;
      item.wait_fence_count = 1;
      item.update_fence_count = 1;
      item.wait_fences.set((const void *)(uintptr_t)wait_idx);
      item.update_fences.set((const void *)(uintptr_t)update_idx);
      item.u.temporal_scale.scaler = data->scaler->scaler();
      item.u.temporal_scale.color = data->input.texture();
      item.u.temporal_scale.output = data->output.texture();
      item.u.temporal_scale.depth = data->depth.texture();
      item.u.temporal_scale.motion = data->motion_vector.texture();
      item.u.temporal_scale.exposure = data->exposure ? data->exposure.texture().handle : NULL_OBJECT_HANDLE;
      item.u.temporal_scale.fence = data->scaler->fence();
      item.u.temporal_scale.props.set(&data->props);
      builder.items.push_back(item);
      break;
    }
    }
  }

  void
  FinalizeBatchPointers(PassBatchBuilder &builder) {
    for (auto &item : builder.items) {
      if (item.wait_fence_count)
        item.wait_fences.set(builder.fence_ops.data() + (uintptr_t)item.wait_fences.get());
      if (item.update_fence_count)
        item.update_fences.set(builder.fence_ops.data() + (uintptr_t)item.update_fences.get());
      if (item.type == WMTPassBatchTypeRender) {
        item.u.render.render_pass_info.set(
            builder.render_infos.data() + (uintptr_t)item.u.render.render_pass_info.get()
        );
      }
    }
  }

  InflightCommandBuffer *
  AcquireInflightSlotLocked() {
    while (true) {
      auto cur = inflight_cmdbuf_count_.load(std::memory_order_acquire);
      if (cur < kCommandQueueSize)
        break;
      inflight_cmdbuf_count_.wait(cur, std::memory_order_acquire);
    }
    uint64_t seq = inflight_cmdbuf_seq_.load(std::memory_order_relaxed);
    return &inflight_cmdbuf_pool_[seq % kCommandQueueSize];
  }

  void
  PublishInflightSlotLocked() {
    inflight_cmdbuf_count_.fetch_add(1, std::memory_order_release);
    inflight_cmdbuf_seq_.fetch_add(1, std::memory_order_release);
    inflight_cmdbuf_seq_.notify_one();
  }

  void
  SubmitBatchLocked(PassBatchBuilder &builder, HANDLE semaphore = nullptr) {
    if (builder.Empty())
      return;
    FinalizeBatchPointers(builder);
    auto *inflight = AcquireInflightSlotLocked();
    inflight->cmdbuf = queue_.encodePasses(builder.items.data(), builder.items.size(), true);
    inflight->semaphore = semaphore;
    PublishInflightSlotLocked();
    builder.Clear();
  }

  void
  PreEncode(MTLD3D12GraphicsCommandList *pCommandList) final {
    device_->FlushResidencySet();
    PassBatchBuilder builder;
    for (EncoderData *current = pCommandList->entry; current; current = current->next)
      AppendEncoderToBatch(current, builder);
    if (builder.Empty()) {
      pCommandList->pre_encoded = {};
      pCommandList->pre_encoded_queue = nullptr;
      return;
    }
    FinalizeBatchPointers(builder);
    pCommandList->pre_encoded = queue_.encodePasses(builder.items.data(), builder.items.size(), false);
    pCommandList->pre_encoded_queue = this;
  }

  void STDMETHODCALLTYPE
  ExecuteCommandLists(UINT Count, ID3D12CommandList *const *ppCommandLists) {
    device_->FlushResidencySet();
    // Committing every few passes lets the GPU start while the rest is still being
    // encoded; otherwise a large frame waits for all of its encoding first.
    static const unsigned chunk_encoders = [] {
      auto value = env::getEnvVar("DXMT_CHUNK_ENCODERS");
      return value.empty() ? 8u : (unsigned)std::stoul(value);
    }();
    std::lock_guard<dxmt::mutex> lock(mutex_commit_);
    PassBatchBuilder builder;
    for (unsigned i = 0; i < Count; i++) {
      auto pCommandList = static_cast<MTLD3D12GraphicsCommandList *>(ppCommandLists[i]);
      if (pCommandList->pre_encoded && pCommandList->pre_encoded_queue == this) {
        SubmitBatchLocked(builder);
        auto *inflight = AcquireInflightSlotLocked();
        inflight->cmdbuf = std::move(pCommandList->pre_encoded);
        inflight->semaphore = nullptr;
        pCommandList->pre_encoded = {};
        pCommandList->pre_encoded_queue = nullptr;
        inflight->cmdbuf.commit();
        PublishInflightSlotLocked();
        continue;
      }
      EncoderData *current = pCommandList->entry;
      while (current) {
        if (chunk_encoders && builder.items.size() >= chunk_encoders) {
          SubmitBatchLocked(builder);
        }
        AppendEncoderToBatch(current, builder);
        current = current->next;
      }
    }
    SubmitBatchLocked(builder);
  };

  void STDMETHODCALLTYPE SetMarker(UINT metadata, const void *data, UINT size) {};

  void STDMETHODCALLTYPE BeginEvent(UINT metadata, const void *data, UINT size) {};

  void STDMETHODCALLTYPE EndEvent() {};

  HRESULT STDMETHODCALLTYPE
  Signal(ID3D12Fence *pFence, UINT64 Value) {
    auto scope = StartCommitting();
    auto &cmdbuf = scope.inflight->cmdbuf;
    static_cast<MTLD3D12Fence *>(pFence)->fence->signal(cmdbuf, Value);
    return S_OK;
  };

  HRESULT STDMETHODCALLTYPE
  Wait(ID3D12Fence *pFence, UINT64 Value) {
    auto scope = StartCommitting();
    auto &cmdbuf = scope.inflight->cmdbuf;
    static_cast<MTLD3D12Fence *>(pFence)->fence->wait(cmdbuf, Value);
    return S_OK;
  };

  HRESULT STDMETHODCALLTYPE
  GetTimestampFrequency(UINT64 *pFrequency) {
    // FIXME: stub
    if (pFrequency)
      *pFrequency = 1;
    return S_OK;
  };

  HRESULT STDMETHODCALLTYPE
  GetClockCalibration(UINT64 *gpu_timestamp, UINT64 *cpu_timestamp) {
    return E_NOTIMPL;
  };

  D3D12_COMMAND_QUEUE_DESC *STDMETHODCALLTYPE
  GetDesc(D3D12_COMMAND_QUEUE_DESC *__ret) {
    *__ret = desc_;
    return __ret;
  };

  HRESULT STDMETHODCALLTYPE
  CreateSwapChain(
      IDXGIFactory1 *pFactory, HWND hWnd, const DXGI_SWAP_CHAIN_DESC1 *pDesc,
      const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *pFullscreenDesc, IDXGISwapChain1 **ppSwapChain
  ) {
    return dxmt::CreateSwapChain(pFactory, device_, this, hWnd, pDesc, pFullscreenDesc, ppSwapChain);
  }

  void
  WaitForIdle() override {
    std::lock_guard<dxmt::mutex> lock(mutex_commit_);
    while (true) {
      auto cur = inflight_cmdbuf_count_.load(std::memory_order_acquire);
      if (cur == 0)
        break;
      inflight_cmdbuf_count_.wait(cur, std::memory_order_acquire);
    }
  }

  HRESULT
  PresentWithSpatialScale(
      Presenter *presenter, SpatialScaler *scaler, ID3D12Resource *backbuffer, ID3D12Resource *upscaled_backbuffer,
      HANDLE hLantecyWaitable, double after
  ) override {
    if (!scaler || !upscaled_backbuffer)
      return Present(presenter, backbuffer, hLantecyWaitable, after);

    device_->FlushResidencySet();
    std::lock_guard<dxmt::mutex> lock(mutex_commit_);

    auto *src_res = reinterpret_cast<MTLD3D12Resource *>(backbuffer);
    auto *dst_res = reinterpret_cast<MTLD3D12Resource *>(upscaled_backbuffer);
    auto &src_view = src_res->texture->view(src_res->texture->fullView);
    auto &dst_view = dst_res->texture->view(dst_res->texture->fullView);

    auto state = presenter->synchronizeLayerProperties();

    WMTFenceOp scale_wait{fence_.handle, 0};
    WMTFenceOp scale_update{fence_.handle, 0};
    WMTFenceOp present_wait{fence_.handle, WMTRenderStageFragment};
    WMTFenceOp present_update{fence_.handle, WMTRenderStageFragment};

    WMTPassBatchItem items[2]{};
    items[0].type = WMTPassBatchTypeSpatialScale;
    items[0].wait_fences.set(&scale_wait);
    items[0].wait_fence_count = 1;
    items[0].update_fences.set(&scale_update);
    items[0].update_fence_count = 1;
    items[0].u.spatial_scale.scaler = scaler->scaler();
    items[0].u.spatial_scale.color = src_view.texture;
    items[0].u.spatial_scale.output = dst_view.texture;
    items[0].u.spatial_scale.fence = scaler->fence();

    presenter->fillPresentBatchItem(
        items[1], dst_view.texture, &state.metadata, after, dst_res->texture->width(), dst_res->texture->height()
    );
    items[1].wait_fences.set(&present_wait);
    items[1].wait_fence_count = 1;
    items[1].update_fences.set(&present_update);
    items[1].update_fence_count = 1;

    auto *inflight = AcquireInflightSlotLocked();
    inflight->cmdbuf = queue_.encodePasses(items, 2, true);
    inflight->semaphore = hLantecyWaitable;
    PublishInflightSlotLocked();

    return S_OK;
  }

  HRESULT
  Present(Presenter *presenter, ID3D12Resource *backbuffer, HANDLE hLantecyWaitable, double after) {
    device_->FlushResidencySet();
    std::lock_guard<dxmt::mutex> lock(mutex_commit_);

    auto g = reinterpret_cast<MTLD3D12Resource *>(backbuffer);
    auto &view = g->texture->view(g->texture->fullView);

    auto state = presenter->synchronizeLayerProperties();
    WMTFenceOp wait_op{fence_.handle, WMTRenderStageFragment};
    WMTFenceOp update_op{fence_.handle, WMTRenderStageFragment};
    WMTPassBatchItem item{};
    presenter->fillPresentBatchItem(
        item, view.texture, &state.metadata, after, g->texture->width(), g->texture->height()
    );
    item.wait_fences.set(&wait_op);
    item.wait_fence_count = 1;
    item.update_fences.set(&update_op);
    item.update_fence_count = 1;

    auto *inflight = AcquireInflightSlotLocked();
    inflight->cmdbuf = queue_.encodePasses(&item, 1, true);
    inflight->semaphore = hLantecyWaitable;
    PublishInflightSlotLocked();

    return S_OK;
  }
};

HRESULT
CreateCommandQueue(MTLD3D12Device *pDevice, const D3D12_COMMAND_QUEUE_DESC *pDesc, REFIID riid, void **ppCommandQueue) {
  auto command_queue = Com(new MTLD3D12CommandQueueImpl(pDevice));
  HRESULT hr = command_queue->Initialize(pDesc);
  if (FAILED(hr))
    return hr;
  return command_queue->QueryInterface(riid, ppCommandQueue);
};

} // namespace dxmt