#include <sys/wait.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>
#include <new>
#include <string>
#include <string_view>
#include <vector>

#include "llvmvm/core/bump_arena.h"
#include "tests/common/test_harness.h"

namespace {

using llvmvm::BumpArena;

bool isAligned(const void* p, size_t align) { return reinterpret_cast<uintptr_t>(p) % align == 0; }

bool isZero(const char* p, size_t n) {
  for (size_t i = 0; i < n; ++i) {
    if (p[i] != 0) return false;
  }
  return true;
}

LLVMVM_TEST(BumpArena, AlignmentZeroingAndNoOverlap) {
  BumpArena arena;
  struct Allocation {
    char* p;
    size_t size;
    char fill;
  };
  std::vector<Allocation> all;
  size_t requested = 0;
  // Sizes and alignments chosen to cross many block boundaries, with a few oversized requests.
  for (size_t i = 0; i < 20000; ++i) {
    const size_t align = size_t{1} << (i % 13);  // 1 .. 4096
    const size_t size = i % 977 == 0 ? 700 * 1024 : (i * 7919) % 300;
    auto* p = static_cast<char*>(arena.allocate(size, align));
    ASSERT_TRUE(p != nullptr && isAligned(p, align));
    ASSERT_TRUE(isZero(p, size));
    const char fill = static_cast<char>(i % 127 + 1);
    std::memset(p, fill, size);
    all.push_back({p, size, fill});
    requested += size;
  }
  for (const auto& a : all) {
    for (size_t i = 0; i < a.size; ++i) ASSERT_TRUE(a.p[i] == a.fill);
  }
  ASSERT_TRUE(arena.bytesUsed() >= requested);
  ASSERT_TRUE(arena.bytesReserved() >= arena.bytesUsed());
}

LLVMVM_TEST(BumpArena, PacksDenselyAndGrowsGeometrically) {
  BumpArena arena;
  ASSERT_TRUE(arena.bytesReserved() == 0);  // Nothing is mapped until first use.
  char* prev = arena.allocateArray<char>(24);
  ASSERT_TRUE(arena.bytesReserved() == BumpArena::kMinBlock);
  for (int i = 0; i < 100; ++i) {
    char* p = arena.allocateArray<char>(24);
    ASSERT_TRUE(p == prev + 24);
    prev = p;
  }
  // An oversized request must not waste the rest of the current block.
  arena.allocate(3 * BumpArena::kMaxBlock);
  ASSERT_TRUE(arena.allocateArray<char>(24) == prev + 24);

  const size_t before = arena.bytesReserved();
  for (size_t i = 0; i < 16 * BumpArena::kMaxBlock / 64; ++i) arena.allocate(64, 8);
  ASSERT_TRUE(arena.bytesReserved() - before < 18 * BumpArena::kMaxBlock);
}

LLVMVM_TEST(BumpArena, CopyString) {
  BumpArena arena;
  const std::string long_name(200000, 'x');
  for (std::string_view s : {std::string_view("obj/base/foo.o#0"), std::string_view(""),
                             std::string_view("embedded\0nul", 12), std::string_view(long_name)}) {
    const std::string_view copy = arena.copyString(s);
    ASSERT_TRUE(copy == s && copy.data() != s.data());
    ASSERT_TRUE(copy.data()[copy.size()] == '\0');
  }
}

LLVMVM_TEST(BumpArena, RejectsInvalidRequests) {
  BumpArena arena;
  for (auto [size, align] : {std::pair<size_t, size_t>{8, 3}, {8, 0}, {8, 8192}, {SIZE_MAX, 8}}) {
    bool threw = false;
    try {
      arena.allocate(size, align);
    } catch (const std::bad_alloc&) {
      threw = true;
    }
    ASSERT_TRUE(threw);
  }
  ASSERT_TRUE(isAligned(arena.allocate(8), alignof(std::max_align_t)));
}

LLVMVM_TEST(BumpArena, ForkedProcessesDoNotSeeEachOthersWrites) {
  BumpArena arena;
  int* shared = arena.allocateArray<int>(1);
  *shared = 1;
  const pid_t pid = ::fork();
  ASSERT_TRUE(pid >= 0);
  if (pid == 0) {
    int* mine = arena.allocateArray<int>(1);  // Same address as the parent's next allocation
    *mine = 99;
    *shared = 2;
    ::_exit(*mine == 99 && *shared == 2 ? 0 : 1);
  }
  int status = 0;
  ASSERT_TRUE(::waitpid(pid, &status, 0) == pid);
  ASSERT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  ASSERT_TRUE(*shared == 1);
  ASSERT_TRUE(*arena.allocateArray<int>(1) == 0);
}

}  // namespace

LLVMVM_TEST_MAIN()
