#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <llvm/ExecutionEngine/Orc/SymbolStringPool.h>

#include "llvmvm/core/types.h"
#include "llvmvm/jit/symbol_registry.h"
#include "tests/common/test_harness.h"

namespace {

using namespace llvmvm;
using jit::SymbolRegistry;

constexpr uint64_t kBase = 0x10000000;
constexpr size_t kSize = 16 * 1024 * 1024;

std::string demangle(const std::string& name, size_t cap = 256) {
  std::vector<char> buf(cap);
  const size_t n = jit::demangleAsyncSignalSafe(name, buf.data(), cap);
  return std::string(buf.data(), n);
}

LLVMVM_TEST(SymbolRegistry, LookupBoundariesAliasesAndUnsizedLabels) {
  auto pool = std::make_shared<llvm::orc::SymbolStringPool>();
  SymbolRegistry reg(kBase, kSize);
  // The range crosses a 64 KiB bucket boundary.
  const uint64_t start = kBase + 0xff00;
  ASSERT_TRUE(reg.add("m.o#0", 3, start, start + 0x400,
                      {{pool->intern("m.o#0::_ZL5localv$llvmvm_v3"), 0x200, 0x80},
                       {pool->intern("_ZN1WC2Ev$llvmvm_v3"), 0, 0x40},
                       {pool->intern("_ZN1WC1Ev$llvmvm_v3"), 0, 0x40},
                       {pool->intern("asm_label"), 0x300, 0}},
                      0) != 0);

  auto first = reg.lookup(start);
  ASSERT_TRUE(first.has_value());
  // Of several names for one address, the alphabetically first wins, whatever the input order.
  ASSERT_TRUE(first->symbol == "_ZN1WC1Ev" && first->demangled == "W::W()");
  ASSERT_TRUE(first->module == "m.o#0" && first->generation == 3 && first->start == start);
  ASSERT_TRUE(reg.lookup(start + 0x3f).has_value());
  ASSERT_TRUE(!reg.lookup(start + 0x40).has_value());  // Gap between functions
  ASSERT_TRUE(reg.lookup(start + 0x27f)->symbol == "_ZL5localv");
  ASSERT_TRUE(reg.lookup(start + 0x3ff)->symbol == "asm_label");
  ASSERT_TRUE(!reg.lookup(start - 1).has_value());
  ASSERT_TRUE(!reg.lookup(start + 0x400).has_value());
  ASSERT_TRUE(!reg.lookup(0).has_value());
  ASSERT_TRUE(!reg.lookup(UINT64_MAX).has_value());
  ASSERT_TRUE(reg.add("out.o", 1, kBase - 16, kBase, {{pool->intern("x"), 0, 16}}, 0) == 0);
}

LLVMVM_TEST(SymbolRegistry, RemovalUnderConcurrentLookups) {
  auto pool = std::make_shared<llvm::orc::SymbolStringPool>();
  SymbolRegistry reg(kBase, kSize);
  reg.add("keep.o", 1, kBase, kBase + 0x100, {{pool->intern("keep"), 0, 0x100}}, 0);

  std::atomic<bool> stop{false};
  std::atomic<uint64_t> bad{0};
  std::atomic<uint64_t> swapped_hits{0};
  std::vector<std::thread> readers;
  for (int t = 0; t < 4; ++t) {
    readers.emplace_back([&]() {
      while (!stop.load()) {
        SymbolRegistry::ReadGuard guard(reg);
        SymbolRegistry::Match m;
        if (!reg.lookupAsyncSignalSafe(kBase + 0x80, guard, &m) || m.symbol != "keep") ++bad;
        if (reg.lookupAsyncSignalSafe(kBase + 0x180, guard, &m)) {
          if (m.symbol != "swapped" || m.module != "swap.o") ++bad;
          ++swapped_hits;
        }
      }
    });
  }
  for (uint64_t gen = 2; gen < 20000; ++gen) {
    reg.add("swap.o", static_cast<GenerationId>(gen), kBase + 0x100, kBase + 0x200,
            {{pool->intern("swapped$llvmvm_v" + std::to_string(gen)), 0, 0x100}}, gen);
    reg.removeResource(gen);
  }
  stop = true;
  for (auto& t : readers) t.join();
  ASSERT_TRUE(bad.load() == 0);
  ASSERT_TRUE(swapped_hits.load() > 0);
  ASSERT_TRUE(reg.tableCount() == 1 && reg.symbolCount() == 1);
  ASSERT_TRUE(!reg.lookup(kBase + 0x180).has_value());
}

LLVMVM_TEST(SymbolRegistry, SignalSafeDemangler) {
  const std::pair<const char*, const char*> kCases[] = {
      {"_Z3foov", "foo"},
      {"_ZN3app6Widget4pokeEPi", "app::Widget::poke"},
      {"_ZNK3app6Widget4sizeEv", "app::Widget::size"},
      {"_ZN3app6WidgetC2Ev", "app::Widget::Widget"},
      {"_ZN3app6WidgetD0Ev", "app::Widget::~Widget"},
      {"_ZN12_GLOBAL__N_15crashEv", "(anonymous namespace)::crash"},
      {"_ZL6helperi", "helper"},
      {"_ZN3app3mapIiNS_3KeyEE3getERKS1_", "app::map<...>::get"},
      {"_ZN3app5applyILi42ELb1EEEvv", "app::apply<...>"},
      {"_ZN3app1AIFvPKcELNS_4KindE3EE3runEv", "app::A<...>::run"},
      {"_ZNSt6vectorIiSaIiEE9push_backEOi", "std::vector<...>::push_back"},
      {"_ZN3appeqERKNS_1AES2_", "app::operator=="},
      {"_ZZN3app3runEvENKUlvE_clEv", "app::run::{lambda}::operator()"},
      {"_ZTv0_n24_N3app1BD1Ev", "thunk to app::B::~B"},
      // Unsupported or malformed input is printed unchanged.
      {"main", "main"},
      {"_Z", "_Z"},
      {"_ZN3app", "_ZN3app"},
      {"_Z99999999999999999999x", "_Z99999999999999999999x"},
      {"", ""},
  };
  for (const auto& [mangled, want] : kCases) {
    const std::string got = demangle(mangled);
    if (got != want) {
      std::fprintf(stderr, "demangle(%s) = '%s', want '%s'\n", mangled, got.c_str(), want);
    }
    ASSERT_TRUE(got == want);
  }
  ASSERT_TRUE(demangle("_ZN3app6Widget4pokeEPi", 8) == "app::Wi");
  // Hostile nesting must neither overflow the stack nor hang.
  ASSERT_TRUE(!demangle("_Z1fI" + std::string(100000, 'P') + "iEvv").empty());
  ASSERT_TRUE(!demangle("_Z1f" + std::string(100000, 'I')).empty());
}

}  // namespace

LLVMVM_TEST_MAIN()
