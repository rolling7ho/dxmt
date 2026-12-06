#include "dxmt_shader_cache.hpp"
#include "util_env.hpp"
#include "util_string.hpp"
#include <memory>

namespace dxmt {

ShaderCache &
ShaderCache::getInstance(WMTMetalVersion version) {
  static dxmt::mutex mutex;
  static std::unordered_map<WMTMetalVersion, std::unique_ptr<ShaderCache>> caches;

  std::lock_guard<dxmt::mutex> lock(mutex);
  auto iter = caches.find(version);
  if (iter == caches.end()) {
    auto inserted = caches.insert({version, std::make_unique<ShaderCache>(version)});
    return *inserted.first->second;
  }
  return *iter->second;
}

ShaderCache &
ShaderCache::getNamedInstance(const std::string &db_filename, uint64_t cache_version) {
  static dxmt::mutex mutex;
  static std::unordered_map<std::string, std::unique_ptr<ShaderCache>> caches;

  std::string map_key = db_filename + "#" + std::to_string(cache_version);
  std::lock_guard<dxmt::mutex> lock(mutex);
  auto iter = caches.find(map_key);
  if (iter == caches.end()) {
    auto inserted = caches.insert({map_key, std::make_unique<ShaderCache>(db_filename, cache_version)});
    return *inserted.first->second;
  }
  return *iter->second;
}

void
ShaderCache::initWithFilename(const std::string &db_filename, uint64_t cache_version) {
  if (env::getEnvVar("DXMT_SHADER_CACHE") == "0")
    return;
  std::string path;
  if (path = env::getEnvVar("DXMT_SHADER_CACHE_PATH"); !path.empty() && path.starts_with("/")) {
    if (!path.ends_with('/'))
      path += "/";
  } else {
    path = str::format("dxmt/", env::getExeName(), "/");
  }
  path += db_filename;
  scache_writer_ = WMT::CacheWriter::alloc_init(path.c_str(), cache_version);
  scache_reader_ = WMT::CacheReader::alloc_init(path.c_str(), cache_version);
}

ShaderCache::ShaderCache(WMTMetalVersion metal_version) {
  initWithFilename(str::format("shaders_", (unsigned int)metal_version, ".db"), kDXMTShaderCacheVersion);
}

ShaderCache::ShaderCache(const std::string &db_filename, uint64_t cache_version) {
  initWithFilename(db_filename, cache_version);
}

WMT::Reference<WMT::DispatchData>
ShaderCache::get(const void *key, size_t key_len) {
  if (!key || !key_len)
    return {};
  {
    std::lock_guard<dxmt::mutex> lock(recent_mutex_);
    if (!recent_writes_.empty()) {
      std::string k(reinterpret_cast<const char *>(key), key_len);
      auto it = recent_writes_.find(k);
      if (it != recent_writes_.end())
        return it->second;
    }
  }
  if (!scache_reader_)
    return {};
  // CacheReader::get is internally synchronized with an os_unfair_lock in the unixlib.
  return scache_reader_.get(key, key_len);
}

void
ShaderCache::set(const void *key, size_t key_len, WMT::DispatchData value) {
  if (!key || !key_len || !value)
    return;
  {
    std::lock_guard<dxmt::mutex> lock(recent_mutex_);
    std::string k(reinterpret_cast<const char *>(key), key_len);
    auto [it, inserted] = recent_writes_.insert_or_assign(k, WMT::Reference<WMT::DispatchData>(value));
    if (inserted) {
      recent_order_.push_back(std::move(k));
      while (recent_order_.size() > kMaxRecentEntries) {
        recent_writes_.erase(recent_order_.front());
        recent_order_.pop_front();
      }
    }
  }
  if (!scache_writer_)
    return;
  // CacheWriter::set enqueues onto an asynchronous batched GCD writer queue.
  scache_writer_.set(key, key_len, value);
}

} // namespace dxmt
