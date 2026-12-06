#pragma once

#include "log/log.hpp"
#include "util_env.hpp"
#include "util_string.hpp"
#include <atomic>
#include <chrono>
#include <cstdint>

namespace dxmt {

class PipelineStats {
public:
  static PipelineStats &
  getInstance() {
    static PipelineStats instance;
    return instance;
  }

  bool
  enabled() const {
    return enabled_;
  }

  void
  recordAirconv(uint64_t duration_us) {
    if (!enabled_)
      return;
    airconv_compiles_.fetch_add(1, std::memory_order_relaxed);
    airconv_time_us_.fetch_add(duration_us, std::memory_order_relaxed);
    maybeLog();
  }

  void
  recordShaderCacheHit() {
    if (!enabled_)
      return;
    shader_cache_hits_.fetch_add(1, std::memory_order_relaxed);
  }

  void
  recordShaderCacheMiss() {
    if (!enabled_)
      return;
    shader_cache_misses_.fetch_add(1, std::memory_order_relaxed);
  }

  void
  recordArchiveHit() {
    if (!enabled_)
      return;
    archive_hits_.fetch_add(1, std::memory_order_relaxed);
  }

  void
  recordArchiveMiss() {
    if (!enabled_)
      return;
    archive_misses_.fetch_add(1, std::memory_order_relaxed);
  }

  void
  recordPsoCompile(uint64_t duration_us) {
    if (!enabled_)
      return;
    pso_compiles_.fetch_add(1, std::memory_order_relaxed);
    pso_compile_time_us_.fetch_add(duration_us, std::memory_order_relaxed);
    maybeLog();
  }

  void
  recordStall(uint64_t duration_us) {
    if (!enabled_ || duration_us == 0)
      return;
    stall_count_.fetch_add(1, std::memory_order_relaxed);
    stall_time_us_.fetch_add(duration_us, std::memory_order_relaxed);
    uint64_t prev = max_stall_us_.load(std::memory_order_relaxed);
    while (duration_us > prev && !max_stall_us_.compare_exchange_weak(prev, duration_us, std::memory_order_relaxed)) {
    }
    maybeLog();
  }

  void
  recordAsyncDrawSkipped() {
    if (!enabled_)
      return;
    async_draws_skipped_.fetch_add(1, std::memory_order_relaxed);
  }

  void
  logSummary(const char *tag) {
    if (!enabled_)
      return;
    Logger::info(str::format(
        "[PipelineStats:", tag, "] ",
        "shader_cache(hit=", shader_cache_hits_.load(std::memory_order_relaxed),
        " miss=", shader_cache_misses_.load(std::memory_order_relaxed), ") ",
        "airconv(n=", airconv_compiles_.load(std::memory_order_relaxed),
        " ms=", airconv_time_us_.load(std::memory_order_relaxed) / 1000.0, ") ",
        "archive(hit=", archive_hits_.load(std::memory_order_relaxed),
        " miss=", archive_misses_.load(std::memory_order_relaxed), ") ",
        "pso(n=", pso_compiles_.load(std::memory_order_relaxed),
        " ms=", pso_compile_time_us_.load(std::memory_order_relaxed) / 1000.0, ") ",
        "stalls(n=", stall_count_.load(std::memory_order_relaxed),
        " total_ms=", stall_time_us_.load(std::memory_order_relaxed) / 1000.0,
        " max_ms=", max_stall_us_.load(std::memory_order_relaxed) / 1000.0, ") ",
        "async_skipped=", async_draws_skipped_.load(std::memory_order_relaxed)
    ));
  }

private:
  PipelineStats() : enabled_(env::getEnvVar("DXMT_PIPELINE_STATS") == "1") {
    last_log_ms_.store(nowMs(), std::memory_order_relaxed);
  }

  ~PipelineStats() {
    logSummary("exit");
  }

  static uint64_t
  nowMs() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()
    )
        .count();
  }

  void
  maybeLog() {
    uint64_t now = nowMs();
    uint64_t last = last_log_ms_.load(std::memory_order_relaxed);
    if (now >= last + 10000 && last_log_ms_.compare_exchange_strong(last, now, std::memory_order_relaxed)) {
      logSummary("periodic");
    }
  }

  bool enabled_ = false;
  std::atomic_uint64_t last_log_ms_{0};
  std::atomic_uint64_t airconv_compiles_{0};
  std::atomic_uint64_t airconv_time_us_{0};
  std::atomic_uint64_t shader_cache_hits_{0};
  std::atomic_uint64_t shader_cache_misses_{0};
  std::atomic_uint64_t archive_hits_{0};
  std::atomic_uint64_t archive_misses_{0};
  std::atomic_uint64_t pso_compiles_{0};
  std::atomic_uint64_t pso_compile_time_us_{0};
  std::atomic_uint64_t stall_count_{0};
  std::atomic_uint64_t stall_time_us_{0};
  std::atomic_uint64_t max_stall_us_{0};
  std::atomic_uint64_t async_draws_skipped_{0};
};

} // namespace dxmt
