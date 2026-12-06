#pragma once

#include "Metal.hpp"
#include "thread.hpp"
#include <atomic>
#include <cstdint>
#include <string>

namespace dxmt {

class PipelineBinaryArchive {
public:
  PipelineBinaryArchive(WMT::Device device, WMTMetalVersion metal_version, const char *api_tag);
  ~PipelineBinaryArchive();

  PipelineBinaryArchive(const PipelineBinaryArchive &) = delete;
  PipelineBinaryArchive &operator=(const PipelineBinaryArchive &) = delete;

  bool
  enabled() const {
    return write_archive_ != nullptr;
  }

  WMT::Reference<WMT::RenderPipelineState>
  createRenderPipeline(WMT::Device device, WMTRenderPipelineInfo &info, WMT::Error &err);

  WMT::Reference<WMT::RenderPipelineState>
  createMeshRenderPipeline(WMT::Device device, WMTMeshRenderPipelineInfo &info, WMT::Error &err);

  WMT::Reference<WMT::ComputePipelineState>
  createComputePipeline(WMT::Device device, WMTComputePipelineInfo &info, WMT::Error &err);

  void flushNow();

private:
  void markDirty();
  void serializerThread();

  std::string archive_path_;
  WMT::Reference<WMT::BinaryArchive> lookup_archive_;
  WMT::Reference<WMT::BinaryArchive> write_archive_;

  dxmt::mutex serialize_mutex_;
  dxmt::condition_variable serialize_cv_;
  uint64_t dirty_generation_ = 0;
  uint64_t flushed_generation_ = 0;
  bool stop_ = false;
  dxmt::thread serializer_thread_;
};

} // namespace dxmt
