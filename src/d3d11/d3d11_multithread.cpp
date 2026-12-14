#include "d3d11_multithread.hpp"
#include "thread.hpp"
#include "util_bit.hpp"
#include "util_likely.hpp"
#include <atomic>

namespace dxmt {

void d3d11_device_mutex::lock() {
  if (!protected_)
    return;
  uint32_t tid = dxmt::this_thread::get_id();
  uint32_t expected = 0;
  while (!owner_.compare_exchange_weak(expected, tid, std::memory_order_acquire)) {
    if (unlikely(expected == tid))
      break;
    // Spin briefly for short critical sections before sleeping in the OS kernel.
    for (int i = 0; i < 64 && owner_.load(std::memory_order_relaxed); ++i) {
#if defined(DXMT_ARCH_X86)
      _mm_pause();
#elif defined(DXMT_ARCH_ARM64)
      __asm__ __volatile__("yield");
#else
// do nothing
#endif
    }
    if (owner_.load(std::memory_order_relaxed)) {
      waiters_.fetch_add(1, std::memory_order_seq_cst);
      uint32_t current = owner_.load(std::memory_order_seq_cst);
      if (current != 0)
        owner_.wait(current, std::memory_order_relaxed);
      waiters_.fetch_sub(1, std::memory_order_relaxed);
    }
    expected = 0;
  }
  counter_++;
}
void d3d11_device_mutex::unlock() noexcept {
  if (!protected_)
    return;
  counter_--;
  if (likely(counter_ == 0)) {
    owner_.store(0, std::memory_order_seq_cst);
    if (unlikely(waiters_.load(std::memory_order_seq_cst) != 0))
      owner_.notify_one();
  }
}

bool d3d11_device_mutex::set_protected(bool Protected) {
  bool ret = protected_;
  protected_ = Protected;
  if (ret && !Protected) {
    counter_ = 0;
    owner_.store(0, std::memory_order_seq_cst);
    if (unlikely(waiters_.load(std::memory_order_seq_cst) != 0))
      owner_.notify_all();
  }
  return ret;
}
bool d3d11_device_mutex::get_protected() { return protected_; }

}; // namespace dxmt