#include "dxmt_binary_archive.hpp"
#include "dxmt_pipeline_stats.hpp"
#include "log/log.hpp"
#include "util_env.hpp"
#include "util_string.hpp"
#include <chrono>
#include <cstdio>

namespace dxmt {

namespace {

std::string
sanitizeFileComponent(const std::string &name) {
  std::string out;
  out.reserve(name.size());
  for (unsigned char c : name) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
        c == '.') {
      out.push_back((char)c);
    } else {
      out.push_back('_');
    }
  }
  return out.empty() ? "unknown" : out;
}

} // namespace

PipelineBinaryArchive::PipelineBinaryArchive(WMT::Device device, WMTMetalVersion metal_version, const char *api_tag) {
  if (env::getEnvVar("DXMT_SHADER_CACHE") == "0" || env::getEnvVar("DXMT_BINARY_ARCHIVE") == "0")
    return;

  uint64_t os_major = 0, os_minor = 0, os_patch = 0;
  WMTGetOSVersion(&os_major, &os_minor, &os_patch);
  uint64_t reg_id = device.registryID();

  std::string dir;
  if (dir = env::getEnvVar("DXMT_SHADER_CACHE_PATH"); !dir.empty() && dir.starts_with("/")) {
    if (!dir.ends_with('/'))
      dir += "/";
  } else {
    dir = str::format("dxmt/", env::getExeName(), "/");
  }

  char suffix[128];
  snprintf(
      suffix, sizeof(suffix), "pipelines_%s_%s_%u_%llu_%llu_%llx.metalarchive",
      api_tag ? api_tag : "dxmt", sanitizeFileComponent(env::getExeName()).c_str(), (unsigned)metal_version,
      (unsigned long long)os_major, (unsigned long long)os_minor, (unsigned long long)reg_id
  );
  archive_path_ = dir + suffix;

  auto pool = WMT::MakeAutoreleasePool();
  WMT::Error err;
  lookup_archive_ = device.newBinaryArchive(archive_path_.c_str(), err);
  WMT::Error write_err;
  write_archive_ = device.newBinaryArchive(archive_path_.c_str(), write_err);
  if (!write_archive_) {
    WARN("PipelineBinaryArchive: failed to initialize archive at ", archive_path_);
    lookup_archive_ = {};
    return;
  }

  serializer_thread_ = dxmt::thread([this]() { serializerThread(); });
}

PipelineBinaryArchive::~PipelineBinaryArchive() {
  if (serializer_thread_.joinable()) {
    {
      std::lock_guard<dxmt::mutex> lock(serialize_mutex_);
      stop_ = true;
    }
    serialize_cv_.notify_all();
    serializer_thread_.join();
  }
}

void
PipelineBinaryArchive::markDirty() {
  {
    std::lock_guard<dxmt::mutex> lock(serialize_mutex_);
    dirty_generation_++;
  }
  serialize_cv_.notify_one();
}

void
PipelineBinaryArchive::flushNow() {
  if (!write_archive_)
    return;
  std::lock_guard<dxmt::mutex> lock(serialize_mutex_);
  if (dirty_generation_ == flushed_generation_)
    return;
  uint64_t target = dirty_generation_;
  auto pool = WMT::MakeAutoreleasePool();
  WMT::Error err;
  write_archive_.serialize(archive_path_.c_str(), err);
  if (err) {
    WARN("PipelineBinaryArchive: serialize failed: ", err.description().getUTF8String());
  } else {
    flushed_generation_ = target;
  }
}

void
PipelineBinaryArchive::serializerThread() {
  env::setThreadName("dxmt-binary-archive");
  std::unique_lock<dxmt::mutex> lock(serialize_mutex_);
  while (true) {
    serialize_cv_.wait(lock, [this]() { return stop_ || dirty_generation_ != flushed_generation_; });

    if (!stop_) {
      // Debounce rapid PSO bursts so serialization coalesces into one disk write.
      uint64_t seen = dirty_generation_;
      while (!stop_) {
        bool changed = serialize_cv_.wait_for(lock, std::chrono::seconds(5), [this, seen]() {
          return stop_ || dirty_generation_ != seen;
        });
        if (stop_ || !changed)
          break;
        seen = dirty_generation_;
      }
    }

    if (dirty_generation_ != flushed_generation_ && write_archive_) {
      uint64_t target = dirty_generation_;
      lock.unlock();
      {
        auto pool = WMT::MakeAutoreleasePool();
        WMT::Error err;
        write_archive_.serialize(archive_path_.c_str(), err);
        if (err) {
          WARN("PipelineBinaryArchive: serialize failed: ", err.description().getUTF8String());
        }
      }
      lock.lock();
      flushed_generation_ = target;
    }

    if (stop_)
      break;
  }
}

WMT::Reference<WMT::RenderPipelineState>
PipelineBinaryArchive::createRenderPipeline(WMT::Device device, WMTRenderPipelineInfo &info, WMT::Error &err) {
  auto t0 = std::chrono::steady_clock::now();
  auto &stats = PipelineStats::getInstance();

  if (lookup_archive_) {
    obj_handle_t lookup_handle = lookup_archive_.handle;
    info.binary_archives_for_lookup.set(&lookup_handle);
    info.num_binary_archives_for_lookup = 1;
    info.fail_on_binary_archive_miss = true;
    info.binary_archive_for_serialization = NULL_OBJECT_HANDLE;

    WMT::Error lookup_err;
    auto hit = device.newRenderPipelineState(info, lookup_err);
    if (hit) {
      stats.recordArchiveHit();
      auto us = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0
      )
                    .count();
      stats.recordPsoCompile(us);
      return hit;
    }
    stats.recordArchiveMiss();
  }

  info.binary_archives_for_lookup.set(nullptr);
  info.num_binary_archives_for_lookup = 0;
  info.fail_on_binary_archive_miss = false;
  info.binary_archive_for_serialization = write_archive_ ? write_archive_.handle : NULL_OBJECT_HANDLE;

  auto pso = device.newRenderPipelineState(info, err);
  if (pso && write_archive_) {
    markDirty();
  }
  auto us = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
                .count();
  stats.recordPsoCompile(us);
  return pso;
}

WMT::Reference<WMT::RenderPipelineState>
PipelineBinaryArchive::createMeshRenderPipeline(WMT::Device device, WMTMeshRenderPipelineInfo &info, WMT::Error &err) {
  auto t0 = std::chrono::steady_clock::now();
  auto &stats = PipelineStats::getInstance();

  if (lookup_archive_) {
    obj_handle_t lookup_handle = lookup_archive_.handle;
    info.binary_archives_for_lookup.set(&lookup_handle);
    info.num_binary_archives_for_lookup = 1;
    info.fail_on_binary_archive_miss = true;
    info.binary_archive_for_serialization = NULL_OBJECT_HANDLE;

    WMT::Error lookup_err;
    auto hit = device.newRenderPipelineState(info, lookup_err);
    if (hit) {
      stats.recordArchiveHit();
      auto us = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0
      )
                    .count();
      stats.recordPsoCompile(us);
      return hit;
    }
    stats.recordArchiveMiss();
  }

  info.binary_archives_for_lookup.set(nullptr);
  info.num_binary_archives_for_lookup = 0;
  info.fail_on_binary_archive_miss = false;
  info.binary_archive_for_serialization = write_archive_ ? write_archive_.handle : NULL_OBJECT_HANDLE;

  auto pso = device.newRenderPipelineState(info, err);
  if (pso && write_archive_) {
    markDirty();
  }
  auto us = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
                .count();
  stats.recordPsoCompile(us);
  return pso;
}

WMT::Reference<WMT::ComputePipelineState>
PipelineBinaryArchive::createComputePipeline(WMT::Device device, WMTComputePipelineInfo &info, WMT::Error &err) {
  auto t0 = std::chrono::steady_clock::now();
  auto &stats = PipelineStats::getInstance();

  if (lookup_archive_) {
    obj_handle_t lookup_handle = lookup_archive_.handle;
    info.binary_archives_for_lookup.set(&lookup_handle);
    info.num_binary_archives_for_lookup = 1;
    info.fail_on_binary_archive_miss = true;
    info.binary_archive_for_serialization = NULL_OBJECT_HANDLE;

    WMT::Error lookup_err;
    auto hit = device.newComputePipelineState(info, lookup_err);
    if (hit) {
      stats.recordArchiveHit();
      auto us = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0
      )
                    .count();
      stats.recordPsoCompile(us);
      return hit;
    }
    stats.recordArchiveMiss();
  }

  info.binary_archives_for_lookup.set(nullptr);
  info.num_binary_archives_for_lookup = 0;
  info.fail_on_binary_archive_miss = false;
  info.binary_archive_for_serialization = write_archive_ ? write_archive_.handle : NULL_OBJECT_HANDLE;

  auto pso = device.newComputePipelineState(info, err);
  if (pso && write_archive_) {
    markDirty();
  }
  auto us = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
                .count();
  stats.recordPsoCompile(us);
  return pso;
}

} // namespace dxmt
