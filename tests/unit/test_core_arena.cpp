#include <sys/mman.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "llvmvm/core/arena.h"
#include "llvmvm/core/config.h"
#include "llvmvm/core/types.h"
#include "tests/common/test_harness.h"

namespace {

using namespace llvmvm;

LLVMVM_TEST(CoreTypes, HashingAndNamingInvariants) {
  uint64_t h1 = xxhash64("ChromeMain");
  uint64_t h2 = xxhash64("ChromeMain");
  uint64_t h3 = xxhash64("ChromeMain2");
  EXPECT_EQ(h1, h2);
  EXPECT_NE(h1, h3);

  // Known SHA256("abc") = ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad
  std::string abc_sha = sha256Hex("abc");
  EXPECT_EQ(abc_sha.size(), 64u);
  EXPECT_EQ(abc_sha,
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

  std::string empty_sha = sha256Hex("");
  EXPECT_EQ(empty_sha,
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

  std::string local = makeLocalCanonicalName("obj/foo/bar.o#0", "helper");
  EXPECT_EQ(local, "obj/foo/bar.o#0::helper");

  std::string ver = makeVersionedBodyName(local, 3);
  EXPECT_EQ(ver, "obj/foo/bar.o#0::helper$llvmvm_v3");

  std::string dem = demangleSymbol("_Z3fooii");
  EXPECT_TRUE(dem.find("foo") != std::string::npos);
  EXPECT_TRUE(dem.find("int") != std::string::npos);
}

LLVMVM_TEST(CoreConfig, ProcessRoleDetection) {
  EXPECT_EQ(detectProcessRole({"./app"}, false), ProcessRole::Standalone);
  EXPECT_EQ(detectProcessRole({"./chrome-vm"}, true), ProcessRole::Browser);
  EXPECT_EQ(detectProcessRole({"./chrome-vm", "--type=renderer"}, true),
            ProcessRole::Renderer);
  EXPECT_EQ(detectProcessRole({"./chrome-vm", "--type=gpu-process"}, true),
            ProcessRole::Gpu);
  EXPECT_EQ(detectProcessRole({"./chrome-vm", "--type=utility"}, true),
            ProcessRole::Utility);
  EXPECT_EQ(detectProcessRole({"./chrome-vm", "--type=zygote"}, true),
            ProcessRole::Zygote);
  EXPECT_EQ(processRoleToString(ProcessRole::Renderer), "renderer");
  EXPECT_EQ(processRoleToString(ProcessRole::Gpu), "gpu");
  EXPECT_EQ(processRoleToString(ProcessRole::Browser), "browser");
}

LLVMVM_TEST(VMArena, FullTwoGiBContiguousPartitioning) {
  VMArena arena;
  constexpr size_t kTotal = 2ULL * 1024 * 1024 * 1024;
  constexpr size_t kTramp = 64ULL * 1024 * 1024;
  constexpr size_t kDisp = 32ULL * 1024 * 1024;

  ASSERT_OK(arena.initialize(kTotal, kTramp, kDisp));
  EXPECT_NE(arena.base(), nullptr);
  EXPECT_EQ(arena.totalSize(), kTotal);
  EXPECT_EQ(arena.trampolineSize(), kTramp);
  EXPECT_EQ(arena.dispatchSize(), kDisp);
  EXPECT_EQ(arena.jitSlabSize(), kTotal - kTramp - kDisp);

  // Strict contiguity: every address in [base, base + 2 GiB) is within +-2 GiB
  uintptr_t base_u = reinterpret_cast<uintptr_t>(arena.base());
  uintptr_t tramp_u = reinterpret_cast<uintptr_t>(arena.trampolineBase());
  uintptr_t disp_u = reinterpret_cast<uintptr_t>(arena.dispatchBase());
  uintptr_t slab_u = reinterpret_cast<uintptr_t>(arena.jitSlabBase());
  EXPECT_EQ(tramp_u, base_u);
  EXPECT_EQ(disp_u, tramp_u + kTramp);
  EXPECT_EQ(slab_u, disp_u + kDisp);

  // Allocate, write, protect RX, execute tiny ret stub, and free
  auto p1_res = arena.allocateJitPages(4096, 4096);
  ASSERT_OK(p1_res);
  void* p1 = p1_res.value();
  EXPECT_EQ(reinterpret_cast<uintptr_t>(p1) % 4096, 0u);
  EXPECT_GE(reinterpret_cast<uintptr_t>(p1), slab_u);
  EXPECT_LT(reinterpret_cast<uintptr_t>(p1) - tramp_u, 0x80000000ULL);

  // Write `mov eax, 1337; ret` (b8 39 05 00 00 c3)
  uint8_t code[6] = {0xb8, 0x39, 0x05, 0x00, 0x00, 0xc3};
  std::memcpy(p1, code, sizeof(code));
  ASSERT_OK(arena.protectPages(p1, 4096, PROT_READ | PROT_EXEC));
  auto fn = reinterpret_cast<int (*)()>(p1);
  EXPECT_EQ(fn(), 1337);

  size_t used_before_free = arena.jitBytesUsed();
  EXPECT_GE(used_before_free, 4096u);
  ASSERT_OK(arena.freeJitPages(p1, 4096));

  // Verify free-list reuse + 64K alignment
  auto p2_res = arena.allocateJitPages(4096, 4096);
  ASSERT_OK(p2_res);
  auto p3_res = arena.allocateJitPages(8192, 65536);
  ASSERT_OK(p3_res);
  EXPECT_EQ(reinterpret_cast<uintptr_t>(p3_res.value()) % 65536, 0u);
}

}  // namespace

LLVMVM_TEST_MAIN()
