#pragma once

#include "Metal.hpp"
#include "log/log.hpp"
#include "thread.hpp"
#include "util_math.hpp"
#include <mutex>
#include <queue>

namespace dxmt {

constexpr size_t kStagingBlockSize = 0x2000000; // 32MB
constexpr size_t kStagingBlockSizeForDeferredContext = 0x200000; // 2MB
constexpr size_t kStagingBlockLifetime = 300;

template <typename Allocator, size_t BlockSize = kStagingBlockSize, class mutex = dxmt::mutex> class RingBumpState {

public:

  static constexpr size_t block_size = BlockSize;

  RingBumpState(Allocator &&allocator) : allocator_(std::move(allocator)) {}

  std::pair<typename Allocator::Block &, uint64_t>
  allocate(uint64_t seq_id, uint64_t coherent_id, size_t size, size_t alignment);

  void free_blocks(uint64_t coherent_id);

private:
  struct Allocation {
    size_t allocated_size;
    size_t total_size;
    uint64_t last_used_seq_id;
    uint64_t inc_time_to_live;
    Allocator::Block block;
  };

  Allocation &allocate_or_reuse_block(uint64_t seq_id, uint64_t coherent_id, size_t block_size);

  std::pair<typename Allocator::Block &, uint64_t>
  suballocate(Allocation &allocation, size_t size, size_t alignment) {
    auto offset = align(allocation.allocated_size, alignment);
    allocation.allocated_size = offset + size;
    return {allocation.block, offset};
  };

  std::queue<Allocation> fifo;
  std::vector<Allocation> adhoc_pool_;
  size_t adhoc_pool_bytes_ = 0;
  static constexpr size_t kMaxAdhocPoolBytes = 64ull * 1024ull * 1024ull;
  mutex mutex_;
  Allocator allocator_;
};

class GpuPrivateBufferBlockAllocator {
public:
  GpuPrivateBufferBlockAllocator(WMT::Device device, WMTResourceOptions block_options) {
    device_ = device;
    buffer_info_.memory.set(nullptr);
    buffer_info_.options = block_options;
  }

  class Block {
  public:
    WMT::Reference<WMT::Buffer> buffer;
    uint64_t gpu_address;

    Block() = default;
    Block(const Block &copy) = delete;
    Block(Block &&move) = default;
    Block &operator=(Block &&move) = default;
  };

  Block
  allocate(size_t block_size) {
    Block block{};
    buffer_info_.length = block_size;
    block.buffer = device_.newBuffer(buffer_info_);
    block.gpu_address = buffer_info_.gpu_address;
    return block;
  };

private:
  WMT::Device device_;
  WMTBufferInfo buffer_info_;
};

class StagingBufferBlockAllocator {
public:
  StagingBufferBlockAllocator(WMT::Device device, WMTResourceOptions block_options, bool placed_buffer = true) {
    device_ = device;
    buffer_info_ = block_options;
    placed_buffer_ = placed_buffer;
  }

  class Block {
  public:
    WMT::Reference<WMT::Buffer> buffer;
    uint64_t gpu_address;
    void *mapped_address;
    bool owns_memory = false;

    ~Block() {
      if (mapped_address && owns_memory) {
        free(mapped_address);
      }
      mapped_address = nullptr;
      owns_memory = false;
    };

    Block() = default;

    Block(const Block &) = delete;
    Block(Block &&move) noexcept {
      buffer = std::move(move.buffer);
      gpu_address = move.gpu_address;
      mapped_address = move.mapped_address;
      owns_memory = move.owns_memory;
      move.mapped_address = nullptr;
      move.owns_memory = false;
    };
    Block &
    operator=(Block &&move) noexcept {
      if (this != &move) {
        if (mapped_address && owns_memory) {
          free(mapped_address);
        }
        buffer = std::move(move.buffer);
        gpu_address = move.gpu_address;
        mapped_address = move.mapped_address;
        owns_memory = move.owns_memory;
        move.mapped_address = nullptr;
        move.owns_memory = false;
      }
      return *this;
    };
  };

  Block
  allocate(size_t block_size) {
    Block block{};
    block.owns_memory = placed_buffer_;
    block.mapped_address = placed_buffer_ ? malloc(block_size) : nullptr;
    WMTBufferInfo info;
    info.options = buffer_info_;
    info.memory.set(block.mapped_address);
    info.length = block_size;
    block.buffer = device_.newBuffer(info);
    block.gpu_address = info.gpu_address;
    if (!placed_buffer_ && !(buffer_info_ & WMTResourceStorageModeManaged)) {
      block.mapped_address = info.memory.get_accessible_or_null();
    }
    return block;
  };

private:
  WMT::Device device_;
  WMTResourceOptions buffer_info_;
  bool placed_buffer_;
};

class HostBufferBlockAllocator {
public:
  class Block {
  public:
    void *ptr;

    Block() = default;

    Block(const Block &) = delete;
    Block(Block &&move) noexcept {
      ptr = move.ptr;
      move.ptr = nullptr;
    };
    Block &
    operator=(Block &&move) noexcept {
      if (this != &move) {
        if (ptr)
          free(ptr);
        ptr = move.ptr;
        move.ptr = nullptr;
      }
      return *this;
    };

    ~Block() {
      if (ptr) {
        free(ptr);
        ptr = nullptr;
      }
    };
  };

  Block
  allocate(size_t block_size) {
    Block block{};
    block.ptr = malloc(block_size);
    return block;
  };
};

template <typename Allocator, size_t BlockSize, class mutex>
std::pair<typename Allocator::Block &, uint64_t>
RingBumpState<Allocator, BlockSize, mutex>::allocate(
    uint64_t seq_id, uint64_t coherent_id, size_t size, size_t alignment
) {
  std::lock_guard<mutex> lock(mutex_);
  while (!fifo.empty()) {
    auto &latest = fifo.back();
    if ((align(latest.allocated_size, alignment) + size) > latest.total_size) {
      break;
    }
    latest.last_used_seq_id = seq_id;
    return suballocate(latest, size, alignment);
  }
  return suballocate(
      allocate_or_reuse_block(
          seq_id, coherent_id, std::max(size, BlockSize) // in case required size is larger than block size
      ),
      size, alignment
  );
};

template <typename Allocator, size_t BlockSize, class mutex>
void
RingBumpState<Allocator, BlockSize, mutex>::free_blocks(uint64_t coherent_id) {
  std::lock_guard<mutex> lock(mutex_);
  if (coherent_id == ~0ull) {
    adhoc_pool_.clear();
    adhoc_pool_bytes_ = 0;
  } else if (!adhoc_pool_.empty()) {
    size_t write = 0;
    for (size_t i = 0; i < adhoc_pool_.size(); i++) {
      auto &entry = adhoc_pool_[i];
      if (++entry.inc_time_to_live > kStagingBlockLifetime) {
        adhoc_pool_bytes_ -= entry.total_size;
      } else {
        if (write != i)
          adhoc_pool_[write] = std::move(entry);
        write++;
      }
    }
    adhoc_pool_.resize(write);
  }
  while (!fifo.empty()) {
    auto &front = fifo.front();
    if (front.last_used_seq_id > coherent_id)
      break;
    auto expired = (coherent_id - front.last_used_seq_id) > kStagingBlockLifetime ||
                   front.inc_time_to_live > kStagingBlockLifetime || coherent_id == ~0ull;
    auto adhoc = front.total_size != BlockSize;
    if (adhoc && !expired && adhoc_pool_bytes_ + front.total_size <= kMaxAdhocPoolBytes) {
      front.allocated_size = 0;
      front.inc_time_to_live = 0;
      adhoc_pool_bytes_ += front.total_size;
      adhoc_pool_.push_back(std::move(front));
      fifo.pop();
      continue;
    }
    if (expired || adhoc) {
      // can be deallocated
      fifo.pop();
      continue;
    }
    front.inc_time_to_live++;
    break;
  }
};

template <typename Allocator, size_t BlockSize, class mutex>
RingBumpState<Allocator, BlockSize, mutex>::Allocation &
RingBumpState<Allocator, BlockSize, mutex>::allocate_or_reuse_block(
    uint64_t seq_id, uint64_t coherent_id, size_t block_size
) {
  if (block_size > BlockSize && !adhoc_pool_.empty()) {
    size_t best_idx = adhoc_pool_.size();
    size_t best_size = ~size_t(0);
    for (size_t i = 0; i < adhoc_pool_.size(); i++) {
      auto sz = adhoc_pool_[i].total_size;
      if (sz >= block_size && sz <= block_size * 2 && sz < best_size) {
        best_size = sz;
        best_idx = i;
      }
    }
    if (best_idx < adhoc_pool_.size()) {
      auto reused = std::move(adhoc_pool_[best_idx]);
      adhoc_pool_bytes_ -= reused.total_size;
      adhoc_pool_.erase(adhoc_pool_.begin() + best_idx);
      reused.last_used_seq_id = seq_id;
      reused.allocated_size = 0;
      reused.inc_time_to_live = 0;
      fifo.push(std::move(reused));
      return fifo.back();
    }
  }
  while (!fifo.empty()) {
    auto &front = fifo.front();
    if (front.last_used_seq_id <= coherent_id) {
      if (front.total_size != BlockSize) {
        if (front.total_size >= block_size && front.total_size <= block_size * 2) {
          front.last_used_seq_id = seq_id;
          front.allocated_size = 0;
          front.inc_time_to_live = 0;
          fifo.push(std::move(front));
          fifo.pop();
          return fifo.back();
        }
        if (adhoc_pool_bytes_ + front.total_size <= kMaxAdhocPoolBytes) {
          front.allocated_size = 0;
          front.inc_time_to_live = 0;
          adhoc_pool_bytes_ += front.total_size;
          adhoc_pool_.push_back(std::move(front));
        }
        fifo.pop();
        continue;
      } else if (front.total_size >= block_size) {
        front.last_used_seq_id = seq_id;
        front.allocated_size = 0;
        front.inc_time_to_live = 0;
        fifo.push(std::move(front));
        fifo.pop();
        return fifo.back();
      }
      WARN("forced to allocate new block of size ", block_size);
    }
    break;
  }
  fifo.push({
      .allocated_size = 0,
      .total_size = block_size,
      .last_used_seq_id = seq_id,
      .inc_time_to_live = 0,
      .block = allocator_.allocate(block_size),
  });
  return fifo.back();
};

} // namespace dxmt