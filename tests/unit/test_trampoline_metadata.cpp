#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "llvmvm/core/arena.h"
#include "llvmvm/hotswap/hotswap_manager.h"
#include "llvmvm/hotswap/metadata_store.h"
#include "llvmvm/hotswap/trampoline_table.h"
#include "tests/common/test_harness.h"

namespace {

using namespace llvmvm;
using namespace llvmvm::hotswap;

// Test ABI preservation across trampoline: 6 integer regs + 2 XMM regs
extern "C" int64_t target_v1(int64_t a, int64_t b, int64_t c, int64_t d,
                             int64_t e, int64_t f, double x, double y) {
  return a + b * 2 + c * 3 + d * 4 + e * 5 + f * 6 +
         static_cast<int64_t>(x * 10.0 + y * 100.0) + 1000;
}

extern "C" int64_t target_v2(int64_t a, int64_t b, int64_t c, int64_t d,
                             int64_t e, int64_t f, double x, double y) {
  return a + b * 2 + c * 3 + d * 4 + e * 5 + f * 6 +
         static_cast<int64_t>(x * 10.0 + y * 100.0) + 2000;
}

LLVMVM_TEST(TrampolineTable, AbiPreservationAndConcurrentAtomicSwap) {
  VMArena arena;
  ASSERT_OK(arena.initialize(128ULL * 1024 * 1024, 16ULL * 1024 * 1024,
                             8ULL * 1024 * 1024));

  TrampolineTable table;
  ASSERT_OK(table.initialize(&arena));

  auto slot_res =
      table.getOrCreateSlot("test_fn", reinterpret_cast<void*>(&target_v1));
  ASSERT_OK(slot_res);
  SlotId slot = slot_res.value();

  // Repeated getOrCreateSlot returns the exact same slot & stub address
  auto slot2_res = table.getOrCreateSlot("test_fn", nullptr);
  ASSERT_OK(slot2_res);
  EXPECT_EQ(slot2_res.value(), slot);

  void* stub = table.getStubAddr(slot);
  ASSERT_NE(stub, nullptr);

  // Verify x86_64 encoding: endbr64 (F3 0F 1E FA) + jmp qword ptr [rip + disp32] (FF 25)
  const auto* bytes = reinterpret_cast<const uint8_t*>(stub);
  EXPECT_EQ(bytes[0], 0xF3);
  EXPECT_EQ(bytes[1], 0x0F);
  EXPECT_EQ(bytes[2], 0x1E);
  EXPECT_EQ(bytes[3], 0xFA);
  EXPECT_EQ(bytes[4], 0xFF);
  EXPECT_EQ(bytes[5], 0x25);

  using FnType = int64_t (*)(int64_t, int64_t, int64_t, int64_t, int64_t,
                             int64_t, double, double);
  auto fn = reinterpret_cast<FnType>(stub);

  // 1 + 4 + 9 + 16 + 25 + 36 + 15 + 250 = 356
  EXPECT_EQ(fn(1, 2, 3, 4, 5, 6, 1.5, 2.5), 1356);

  // Hammer stub from 8 threads while flipping between v1 and v2 atomically
  std::atomic<bool> stop{false};
  std::atomic<uint64_t> saw_v1{0};
  std::atomic<uint64_t> saw_v2{0};
  std::atomic<uint64_t> bad_val{0};

  std::vector<std::thread> workers;
  for (int t = 0; t < 8; ++t) {
    workers.emplace_back([&]() {
      while (!stop.load(std::memory_order_relaxed)) {
        int64_t r = fn(1, 2, 3, 4, 5, 6, 1.5, 2.5);
        if (r == 1356) {
          saw_v1.fetch_add(1, std::memory_order_relaxed);
        } else if (r == 2356) {
          saw_v2.fetch_add(1, std::memory_order_relaxed);
        } else {
          bad_val.fetch_add(1, std::memory_order_relaxed);
        }
      }
    });
  }

  for (int i = 0; i < 200; ++i) {
    table.setTarget(slot,
                    reinterpret_cast<void*>((i % 2 == 0) ? &target_v2
                                                         : &target_v1));
    std::this_thread::yield();
  }
  table.setTarget(slot, reinterpret_cast<void*>(&target_v2));
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  stop.store(true, std::memory_order_release);
  for (auto& th : workers) th.join();

  EXPECT_EQ(bad_val.load(), 0u);
  EXPECT_GT(saw_v1.load(), 0u);
  EXPECT_GT(saw_v2.load(), 0u);
  EXPECT_EQ(table.getStubAddr(slot), stub);
  EXPECT_EQ(fn(1, 2, 3, 4, 5, 6, 1.5, 2.5), 2356);
}

static ModuleMetadataExtract makeSampleExtract() {
  ModuleMetadataExtract ex;
  ex.provenance.module_id = "obj/demo/worker.o#0";
  ex.provenance.source_file = "demo/worker.cc";
  ex.provenance.included_headers = {"demo/worker.h", "demo/types.h"};
  ex.provenance.producer = "clang 23.0.0git";
  ex.provenance.bitcode_sha256 = "abcd1234";
  ex.provenance.generation = 1;
  ex.provenance.defined_symbols = {"_Z7computei", "g_counter", "_ZTV7Handler"};
  ex.provenance.referenced_symbols = {"printf", "_Z6helperv"};
  ex.provenance.inlined_sites["_Z10inline_addii"] = {"_Z7computei"};

  SymbolMetadata fn;
  fn.mangled_name = "_Z7computei";
  fn.demangled_name = "compute(int)";
  fn.module_id = ex.provenance.module_id;
  fn.kind = SymbolKind::Function;
  fn.fn_sig = FunctionSignature{0, false, "i32", {"i32"}};
  fn.source_file = "demo/worker.cc";
  fn.source_line = 42;
  ex.symbols.push_back(fn);

  SymbolMetadata gv;
  gv.mangled_name = "g_counter";
  gv.demangled_name = "g_counter";
  gv.module_id = ex.provenance.module_id;
  gv.kind = SymbolKind::GlobalVar;
  gv.size_bytes = 8;
  gv.alignment = 8;
  gv.is_constant = false;
  gv.type_fingerprint = "i64";
  ex.symbols.push_back(gv);

  SymbolMetadata vt;
  vt.mangled_name = "_ZTV7Handler";
  vt.demangled_name = "vtable for Handler";
  vt.module_id = ex.provenance.module_id;
  vt.kind = SymbolKind::VTable;
  vt.size_bytes = 32;
  vt.alignment = 8;
  vt.vtable_slots = {"_ZN7HandlerD1Ev", "_ZN7Handler7computeEi"};
  ex.symbols.push_back(vt);

  TypeSchema ts;
  ts.type_name = "Payload";
  ts.size_bytes = 16;
  ts.alignment = 8;
  ts.from_dwarf = true;
  ts.fields = {{"a", 0, 32, "i32"}, {"b", 64, 64, "double"}};
  ts.layout_hash = sha256Hex("Payload:16:8:a@0:b@64");
  ex.types.push_back(ts);

  ex.trampoline_bindings.push_back({"_Z7computei", "_Z7computei$llvmvm_v1"});
  return ex;
}

extern "C" int spare_target_a() { return 11; }
extern "C" int spare_target_b() { return 22; }

// Creates `count` slots that call `target`. Returns 0 if their stubs work.
int useNewSlots(TrampolineTable& table, const std::string& prefix, int count, int (*target)()) {
  for (int i = 0; i < count; ++i) {
    auto slot = table.getOrCreateSlot(prefix + std::to_string(i), nullptr);
    if (!slot.ok()) return 1;
    void* lazy = table.getOrCreateLazyStub(slot.value());
    if (!lazy || table.getTarget(slot.value()) != lazy) return 2;
    const auto* bytes = static_cast<const uint8_t*>(lazy);
    uint32_t pushed_slot = 0;
    std::memcpy(&pushed_slot, bytes + 5, sizeof(pushed_slot));
    if (bytes[0] != 0xF3 || bytes[4] != 0x68 || pushed_slot != slot.value()) return 3;
    table.setTarget(slot.value(), reinterpret_cast<void*>(target));
    if (reinterpret_cast<int (*)()>(table.getStubAddr(slot.value()))() != target()) return 4;
  }
  return 0;
}

int waitForExitCode(pid_t pid) {
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

LLVMVM_TEST(TrampolineTable, ForkedChildrenUseSpareStubsWithoutCopying) {
  VMArena arena;
  ASSERT_OK(arena.initialize(128ULL * 1024 * 1024, 16ULL * 1024 * 1024,
                             8ULL * 1024 * 1024));
  TrampolineTable table;
  ASSERT_OK(table.initialize(&arena));
  EXPECT_EQ(useNewSlots(table, "parent", 100, spare_target_a), 0);
  EXPECT_EQ(table.spareStubCount(), 0u);
  table.reserveSpareStubs(1000);
  EXPECT_EQ(table.spareStubCount(), 1000u);
  EXPECT_EQ(table.slotCount(), 100u);

  // The children and the parent hand out the same slot numbers for different functions.
  std::vector<pid_t> children;
  for (int c = 0; c < 2; ++c) {
    const pid_t pid = fork();
    if (pid == 0) {
      auto* target = c ? spare_target_a : spare_target_b;
      int rc = useNewSlots(table, "child", 1000, target);
      if (rc == 0 && table.forkCopyCount() != 0) rc = 10;
      // Must not write to the shared pages.
      table.reserveSpareStubs(1000);
      if (rc == 0 && table.spareStubCount() != 0) rc = 11;
      // Running out of spare stubs falls back to private copies.
      if (rc == 0 && useNewSlots(table, "more", 10, target) != 0) rc = 12;
      if (rc == 0 && table.forkCopyCount() != 2) rc = 13;
      auto old_slot = table.lookupSlot("parent0");
      if (rc == 0 && (!old_slot || reinterpret_cast<int (*)()>(
                                       table.getStubAddr(*old_slot))() != 11)) {
        rc = 14;
      }
      _exit(rc);
    }
    children.push_back(pid);
  }
  EXPECT_EQ(useNewSlots(table, "late", 2000, spare_target_a), 0);
  for (pid_t pid : children) EXPECT_EQ(waitForExitCode(pid), 0);
  EXPECT_EQ(table.forkCopyCount(), 0u);

  // Never reserves more than the table can hold.
  table.reserveSpareStubs(UINT32_MAX);
  EXPECT_EQ(table.spareStubCount(), table.capacity() - table.slotCount());
}

LLVMVM_TEST(MetadataStore, SidecarRoundtripAndValidationDiffs) {
  auto ex = makeSampleExtract();

  // .meta sidecar serialization roundtrip
  auto ser_res = MetadataStore::serializeExtract(ex);
  ASSERT_OK(ser_res);
  auto deser_res = MetadataStore::deserializeExtract(ser_res.value());
  ASSERT_OK(deser_res);
  const auto& ex2 = deser_res.value();
  EXPECT_EQ(ex2.provenance.module_id, ex.provenance.module_id);
  EXPECT_EQ(ex2.provenance.source_file, ex.provenance.source_file);
  EXPECT_EQ(ex2.symbols.size(), ex.symbols.size());
  EXPECT_EQ(ex2.types.size(), ex.types.size());
  EXPECT_EQ(ex2.trampoline_bindings.size(), 1u);

  MetadataStore store;
  store.registerModule(ex);
  int dummy_global = 99;
  int dummy_vtable = 100;
  store.updateSymbolBinding("g_counter", kInvalidSlotId, &dummy_global,
                            &dummy_global, Tier::Tier1Jit, 1);
  store.updateSymbolBinding("_ZTV7Handler", kInvalidSlotId, &dummy_vtable,
                            &dummy_vtable, Tier::Tier1Jit, 1);

  EXPECT_EQ(store.moduleCount(), 1u);
  EXPECT_GE(store.symbolCount(), 3u);
  auto deps = store.findDependentModules("_Z6helperv");
  EXPECT_EQ(deps.size(), 1u);
  auto inl = store.findModulesInlining("_Z10inline_addii");
  EXPECT_EQ(inl.size(), 1u);

  // 1) Compatible swap candidate -> 0 Breaking diffs & preserves globals
  auto compat = makeSampleExtract();
  compat.provenance.generation = 2;
  auto diffs_ok = store.validateSwapCandidate(ex.provenance.module_id, compat);
  for (const auto& d : diffs_ok) {
    EXPECT_NE(static_cast<int>(d.severity),
              static_cast<int>(CompatibilityDiff::Severity::Breaking));
  }
  auto preserved = store.collectPreservedGlobals(ex.provenance.module_id,
                                                 compat, false);
  EXPECT_EQ(preserved["g_counter"], static_cast<void*>(&dummy_global));
  EXPECT_EQ(preserved["_ZTV7Handler"], static_cast<void*>(&dummy_vtable));

  // 2) Breaking struct layout change
  auto bad_struct = makeSampleExtract();
  bad_struct.types[0].size_bytes = 24;
  bad_struct.types[0].fields.push_back({"c", 128, 64, "i64"});
  bad_struct.types[0].layout_hash = sha256Hex("Payload:24:8:changed");
  auto diffs_struct =
      store.validateSwapCandidate(ex.provenance.module_id, bad_struct);
  bool found_struct_break = false;
  for (const auto& d : diffs_struct) {
    if (d.severity == CompatibilityDiff::Severity::Breaking &&
        d.category == "struct_layout") {
      found_struct_break = true;
    }
  }
  EXPECT_TRUE(found_struct_break);

  // 3) Breaking function signature change
  auto bad_sig = makeSampleExtract();
  bad_sig.symbols[0].fn_sig =
      FunctionSignature{0, false, "i32", {"i32", "i64"}};
  auto diffs_sig =
      store.validateSwapCandidate(ex.provenance.module_id, bad_sig);
  bool found_sig_break = false;
  for (const auto& d : diffs_sig) {
    if (d.severity == CompatibilityDiff::Severity::Breaking &&
        d.category == "fn_signature") {
      found_sig_break = true;
    }
  }
  EXPECT_TRUE(found_sig_break);

  // 4) Breaking mutable global size change
  auto bad_glob = makeSampleExtract();
  bad_glob.symbols[1].size_bytes = 32;
  auto diffs_glob =
      store.validateSwapCandidate(ex.provenance.module_id, bad_glob);
  bool found_glob_break = false;
  for (const auto& d : diffs_glob) {
    if (d.severity == CompatibilityDiff::Severity::Breaking &&
        d.category == "global_layout") {
      found_glob_break = true;
    }
  }
  EXPECT_TRUE(found_glob_break);

  // 5) Breaking vtable slot count/order change
  auto bad_vt = makeSampleExtract();
  bad_vt.symbols[2].vtable_slots = {"_ZN7Handler5extraEv", "_ZN7HandlerD1Ev",
                                    "_ZN7Handler7computeEi"};
  auto diffs_vt = store.validateSwapCandidate(ex.provenance.module_id, bad_vt);
  bool found_vt_break = false;
  for (const auto& d : diffs_vt) {
    if (d.severity == CompatibilityDiff::Severity::Breaking &&
        d.category == "vtable") {
      found_vt_break = true;
    }
  }
  EXPECT_TRUE(found_vt_break);
}

LLVMVM_TEST(MetadataStore, TemplateStructCollisionAndRealBreak) {
  auto makeLlvmType = [](const std::string& name, uint64_t size,
                         std::vector<StructFieldSchema> fields) {
    TypeSchema ts;
    ts.type_name = name;
    ts.size_bytes = size;
    ts.alignment = 8;
    ts.from_dwarf = false;
    ts.fields = std::move(fields);
    ts.layout_hash = MetadataStore::computeTypeLayoutHash(ts);
    return ts;
  };

  // Gen-1 extract simulating an existing cached `.meta` sidecar on disk:
  // - `foo::Box` + `foo::Box.1` (collided template instantiations in -O2 emission order)
  // - `bar::Wrapper` (only 1 instantiation emitted at -O2)
  // - `PlainData` (unique non-template struct, 8 bytes)
  ModuleMetadataExtract gen1;
  gen1.provenance.module_id = "obj/demo/tpl.o#0";
  gen1.provenance.source_file = "demo/tpl.cc";
  gen1.provenance.generation = 1;
  gen1.types.push_back(makeLlvmType(
      "foo::Box", 24, {{"field_0", 0, 64, "i64"}, {"field_1", 64, 128, "[2xi64]"}}));
  gen1.types.push_back(makeLlvmType("foo::Box.1", 8, {{"field_0", 0, 64, "ptr"}}));
  gen1.types.push_back(makeLlvmType(
      "bar::Wrapper", 24, {{"field_0", 0, 64, "i64"}, {"field_1", 64, 128, "[2xi64]"}}));
  gen1.types.push_back(
      makeLlvmType("PlainData", 8, {{"field_0", 0, 32, "i32"}, {"field_1", 32, 32, "i32"}}));

  MetadataStore store;
  store.registerModule(gen1);

  auto hasBreakingStructDiff = [](const std::vector<CompatibilityDiff>& diffs,
                                  std::string_view type_name) {
    for (const auto& d : diffs) {
      if (d.severity == CompatibilityDiff::Severity::Breaking &&
          d.category == "struct_layout" && d.name == type_name) {
        return true;
      }
    }
    return false;
  };

  // 1) Reversed -O0 emission order for `foo::Box` (8B + .1=24B) AND newly split
  //    `bar::Wrapper` (8B + .1=24B) with unchanged `PlainData` (8B) -> 0 Breaking diffs!
  ModuleMetadataExtract cand_ok;
  cand_ok.provenance.module_id = gen1.provenance.module_id;
  cand_ok.provenance.source_file = gen1.provenance.source_file;
  cand_ok.provenance.generation = 2;
  cand_ok.types.push_back(makeLlvmType("foo::Box", 8, {{"field_0", 0, 64, "ptr"}}));
  cand_ok.types.push_back(makeLlvmType(
      "foo::Box.1", 24, {{"field_0", 0, 64, "i64"}, {"field_1", 64, 128, "[2xi64]"}}));
  cand_ok.types.push_back(makeLlvmType("bar::Wrapper", 8, {{"field_0", 0, 64, "ptr"}}));
  cand_ok.types.push_back(makeLlvmType(
      "bar::Wrapper.1", 24, {{"field_0", 0, 64, "i64"}, {"field_1", 64, 128, "[2xi64]"}}));
  cand_ok.types.push_back(
      makeLlvmType("PlainData", 8, {{"field_0", 0, 32, "i32"}, {"field_1", 32, 32, "i32"}}));

  auto diffs_ok = store.validateSwapCandidate(gen1.provenance.module_id, cand_ok);
  for (const auto& d : diffs_ok) {
    EXPECT_NE(static_cast<int>(d.severity),
              static_cast<int>(CompatibilityDiff::Severity::Breaking));
  }

  // 2) Candidate referencing only a single instantiation of `foo::Box` (8B, no .1)
  //    still passes because gen-1's `.1` marked `foo::Box` ambiguous!
  ModuleMetadataExtract cand_single = cand_ok;
  cand_single.types.clear();
  cand_single.types.push_back(makeLlvmType("foo::Box", 8, {{"field_0", 0, 64, "ptr"}}));
  auto diffs_single = store.validateSwapCandidate(gen1.provenance.module_id, cand_single);
  EXPECT_FALSE(hasBreakingStructDiff(diffs_single, "foo::Box"));

  // 3) Genuine layout change on non-template `PlainData` (8B -> 12B) MUST still reject!
  ModuleMetadataExtract cand_bad = cand_ok;
  cand_bad.types.back() = makeLlvmType(
      "PlainData", 12,
      {{"field_0", 0, 32, "i32"}, {"field_1", 32, 32, "i32"}, {"field_2", 64, 32, "i32"}});
  auto diffs_bad = store.validateSwapCandidate(gen1.provenance.module_id, cand_bad);
  EXPECT_TRUE(hasBreakingStructDiff(diffs_bad, "PlainData"));
  EXPECT_FALSE(hasBreakingStructDiff(diffs_bad, "foo::Box"));
  EXPECT_FALSE(hasBreakingStructDiff(diffs_bad, "bar::Wrapper"));
}

LLVMVM_TEST(EpochReclaimer, Tier0RefcountAndPinnedRollback) {
  EpochReclaimer rec(ReclaimMode::StackScan, 1024);
  std::vector<GenerationResourceHandle> reclaimed;
  rec.setReclaimCallback([&](GenerationResourceHandle h) {
    reclaimed.push_back(h);
  });

  constexpr GenerationResourceHandle kHandle1 = 101;
  RetiredGeneration g1;
  g1.module_id = "mod_a";
  g1.generation = 1;
  g1.retire_epoch = rec.advanceEpoch();
  g1.resource_handle = kHandle1;
  g1.approx_bytes = 4096;

  {
    EpochReclaimer::Tier0FrameGuard guard(&rec, kHandle1);
    rec.retire(g1);
    rec.advanceEpoch();
    // Must NOT reclaim while a Tier 0 frame is active!
    EXPECT_EQ(rec.tryReclaim(true), 0u);
    EXPECT_TRUE(reclaimed.empty());
    // Can still find retired generation for rollback
    auto found = rec.findGeneration("mod_a", 1);
    EXPECT_TRUE(found.has_value());
  }

  // Once Tier 0 frame guard exits, forced reclamation reclaims kHandle1
  EXPECT_GE(rec.tryReclaim(true), 1u);
  ASSERT_EQ(reclaimed.size(), 1u);
  EXPECT_EQ(reclaimed[0], kHandle1);
}

}  // namespace

LLVMVM_TEST_MAIN()
