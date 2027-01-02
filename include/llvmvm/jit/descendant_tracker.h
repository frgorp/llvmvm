#pragma once

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <sys/mman.h>

namespace llvmvm::jit {

// One anonymous mapping per delegated process tree. A grandchild need not run an
// exit hook (or even exit normally) for the zygote to observe its materializations.
class DescendantModuleTracker {
 public:
  explicit DescendantModuleTracker(uint32_t module_count)
      : module_count_(module_count), word_count_((size_t{module_count} + 63) / 64) {
    if (!word_count_) return;
    void* p = mmap(nullptr, word_count_ * sizeof(Word), PROT_READ | PROT_WRITE,
                   MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return;
    words_ = static_cast<Word*>(p);
    for (size_t i = 0; i < word_count_; ++i) std::construct_at(words_ + i, 0);
  }
  ~DescendantModuleTracker() {
    if (words_) munmap(words_, word_count_ * sizeof(Word));
  }
  DescendantModuleTracker(const DescendantModuleTracker&) = delete;
  DescendantModuleTracker& operator=(const DescendantModuleTracker&) = delete;

  bool valid() const { return words_ != nullptr; }

  // Only the bit itself is communicated, never any other process-local data.
  void markLoaded(uint32_t id) noexcept {
    if (words_ && id < module_count_) {
      words_[id / 64].fetch_or(uint64_t{1} << (id % 64), std::memory_order_relaxed);
    }
  }

  template <typename Fn>
  void forEachLoaded(Fn visit) const {
    if (!words_) return;
    for (size_t i = 0; i < word_count_; ++i) {
      uint64_t bits = words_[i].load(std::memory_order_relaxed);
      while (bits) {
        visit(static_cast<uint32_t>(i * 64 + std::countr_zero(bits)));
        bits &= bits - 1;
      }
    }
  }

 private:
  using Word = std::atomic<uint64_t>;
  static_assert(Word::is_always_lock_free);
  const uint32_t module_count_;
  const size_t word_count_;
  Word* words_ = nullptr;
};

}  // namespace llvmvm::jit
