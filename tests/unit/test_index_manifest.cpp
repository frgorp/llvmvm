#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_set>
#include <vector>

#include "llvmvm/core/types.h"
#include "llvmvm/index/indexer.h"
#include "llvmvm/index/manifest_format.h"
#include "llvmvm/index/manifest_reader.h"
#include "tests/common/test_harness.h"

namespace {

namespace fs = std::filesystem;
using namespace llvmvm;
using namespace llvmvm::index;

static std::string runShell(const std::string& cmd) {
  int rc = std::system(cmd.c_str());
  if (rc != 0) {
    return "FAILED rc=" + std::to_string(rc) + " cmd=" + cmd;
  }
  return "";
}

static void writeFile(const fs::path& p, const std::string& content) {
  fs::create_directories(p.parent_path());
  std::ofstream ofs(p);
  ofs << content;
}

static std::string resolveTool(const char* env_var,
                               const fs::path& preferred,
                               const char* fallback) {
  if (const char* v = std::getenv(env_var); v && *v) return v;
  if (fs::exists(preferred)) return preferred.string();
  return fallback;
}

static std::string detectGccFlag() {
  if (const char* v = std::getenv("LLVMVM_GCC_INSTALL_DIR")) {
    return *v ? std::string("--gcc-install-dir=") + v : "";
  }
  const fs::path gcc_root("/usr/lib/gcc/x86_64-linux-gnu");
  const fs::path cxx_root("/usr/include/c++");
  int best_ver = -1;
  std::string best_path;
  std::error_code ec;
  if (fs::is_directory(gcc_root, ec) && fs::is_directory(cxx_root, ec)) {
    for (const auto& entry : fs::directory_iterator(gcc_root, ec)) {
      if (!entry.is_directory(ec)) continue;
      std::string name = entry.path().filename().string();
      if (!fs::is_regular_file(cxx_root / name / "vector", ec)) continue;
      char* end = nullptr;
      long ver = std::strtol(name.c_str(), &end, 10);
      if (end != name.c_str() && static_cast<int>(ver) > best_ver) {
        best_ver = static_cast<int>(ver);
        best_path = entry.path().string();
      }
    }
  }
  return best_path.empty() ? "" : ("--gcc-install-dir=" + best_path);
}

LLVMVM_TEST(ManifestIndex, MultiFormatSplitLtoThinArchiveRlibAndReachability) {
  fs::path tmp = fs::temp_directory_path() /
                 ("llvmvm_unit_index_" + std::to_string(getpid()));
  fs::remove_all(tmp);
  fs::create_directories(tmp);

  const char* home_env = std::getenv("HOME");
  const fs::path home = home_env ? fs::path(home_env) : fs::path(".");
  const char* cr_env = std::getenv("CHROMIUM_SRC");
  const fs::path cr_src =
      (cr_env && *cr_env) ? fs::path(cr_env) : (home / "workspace/chromium/src");
  const char* out_env = std::getenv("CHROMIUM_OUT_DIR");
  const fs::path cr_out =
      (out_env && *out_env) ? fs::path(out_env) : (cr_src / "out/LlvmVm");
  const fs::path llvm_bin = cr_src / "third_party/llvm-build/Release+Asserts/bin";

  const std::string clangxx =
      resolveTool("LLVMVM_CLANGXX", llvm_bin / "clang++", "clang++");
  const std::string clang =
      resolveTool("LLVMVM_CLANG", llvm_bin / "clang", "clang");
  const std::string llvm_ar =
      resolveTool("LLVMVM_LLVM_AR", llvm_bin / "llvm-ar", "llvm-ar");
  const std::string rustc = resolveTool(
      "LLVMVM_RUSTC", cr_src / "third_party/rust-toolchain/bin/rustc", "rustc");
  const std::string rust_sysroot = (cr_out / "local_rustc_sysroot").string();
  const std::string gcc_flag = detectGccFlag();

  // 1. Direct C++23 split-LTO bitcode with virtual class + custom section ref
  writeFile(tmp / "main.cc", R"(
extern "C" int used_from_thin_ar();
extern "C" int rust_mul(int a, int b);
extern "C" int asm_add_ten(int x);
extern "C" int __start_mysec[];
extern "C" int __stop_mysec[];
struct Base { virtual ~Base() = default; virtual int v() const { return 1; } };
struct Derived : Base { int v() const override { return 7; } };
__attribute__((constructor(150))) static void ctor_main() {}
__attribute__((section("mysec"), used)) int sec_entry_main = 11;
int main() {
  Derived d;
  return d.v() + used_from_thin_ar() + rust_mul(2, 3) + asm_add_ten(4) +
         static_cast<int>(__stop_mysec - __start_mysec);
}
)");

  // 2. Thin archive members: one used, one UNUSED (with a static ctor!)
  writeFile(tmp / "ar_used.cc", R"(
__attribute__((constructor(120))) static void ctor_used() {}
__attribute__((section("mysec"), used)) int sec_entry_ar = 22;
extern "C" int used_from_thin_ar() { return 5; }
)");
  writeFile(tmp / "ar_unused.cc", R"(
__attribute__((constructor(101))) static void ctor_unused_should_not_pull() {}
extern "C" int unused_archive_fn() { return 999; }
)");

  // 3. Native ELF assembly with SHT_CREL
  writeFile(tmp / "native.S", R"(
.text
.globl asm_add_ten
.type asm_add_ten, @function
asm_add_ten:
  movl ten_val(%rip), %eax
  addl %edi, %eax
  ret
.size asm_add_ten, .-asm_add_ten
.data
ten_val:
  .long 10
)");

  // 4. Rust .rlib with lib.rmeta + LLVM 23 bitcode .rcgu.o
  writeFile(tmp / "rlib.rs", R"(
#![no_std]
#[unsafe(no_mangle)]
pub extern "C" fn rust_mul(a: i32, b: i32) -> i32 { a.wrapping_mul(b) }
)");

  const std::string lto_flags =
      gcc_flag +
      " -std=c++23 -fPIC -O2 -flto=thin -fsplit-lto-unit "
      "-fwhole-program-vtables -Wa,--crel,--allow-experimental-crel -g";

  ASSERT_EQ(runShell(clangxx + " " + lto_flags + " -c " +
                     (tmp / "main.cc").string() + " -o " +
                     (tmp / "main.o").string()),
            "");
  ASSERT_EQ(runShell(clangxx + " " + lto_flags + " -c " +
                     (tmp / "ar_used.cc").string() + " -o " +
                     (tmp / "ar_used.o").string()),
            "");
  ASSERT_EQ(runShell(clangxx + " " + lto_flags + " -c " +
                     (tmp / "ar_unused.cc").string() + " -o " +
                     (tmp / "ar_unused.o").string()),
            "");
  ASSERT_EQ(runShell("cd " + tmp.string() + " && " + llvm_ar +
                     " -T -S -r -c -D libthin.a ar_used.o ar_unused.o"),
            "");
  ASSERT_EQ(runShell(clang + " " + gcc_flag +
                     " -fPIC -Wa,--crel,--allow-experimental-crel -c " +
                     (tmp / "native.S").string() + " -o " +
                     (tmp / "native.o").string()),
            "");
  std::string sysroot_flag =
      fs::is_directory(rust_sysroot) ? (" --sysroot=" + rust_sysroot) : "";
  ASSERT_EQ(runShell(rustc +
                     " --crate-type=rlib --crate-name=unit_rust "
                     "-C relocation-model=pic -Z split-lto-unit "
                     "-C linker-plugin-lto=yes -C panic=abort -C opt-level=2" +
                     sysroot_flag + " -o " +
                     (tmp / "libunit_rust.rlib").string() + " " +
                     (tmp / "rlib.rs").string()),
            "");

  fs::path manifest_path = tmp / "test.llvmvm.manifest";
  IndexOptions opts;
  opts.output_manifest_path = manifest_path.string();
  opts.base_dir = tmp.string();
  opts.entry_symbol = "main";
  opts.compute_reachability = true;

  ManifestIndexer indexer(opts);
  indexer.addInput({(tmp / "main.o").string(), false, false, 0});
  indexer.addInput({(tmp / "native.o").string(), false, false, 0});
  indexer.addInput({(tmp / "libthin.a").string(), true, false, 1});
  indexer.addInput({(tmp / "libunit_rust.rlib").string(), true, false, 1});
  indexer.addExternalLib("m");
  indexer.addRPath("$ORIGIN");

  auto stats_res = indexer.buildManifest();
  ASSERT_OK(stats_res);
  const auto& st = stats_res.value();
  EXPECT_GE(st.rlib_rmeta_skipped, 1u);
  EXPECT_GE(st.native_elf_objects, 1u);
  EXPECT_GE(st.bitcode_modules, 2u);
  EXPECT_GE(st.active_modules, 4u);

  ManifestReader reader;
  ASSERT_OK(reader.open(manifest_path.string()));
  EXPECT_TRUE(reader.isOpen());
  EXPECT_EQ(reader.entrySymbol(), "main");

  // All reachable symbols must be indexed
  auto main_sym = reader.lookupSymbol("main");
  ASSERT_TRUE(main_sym.has_value());
  auto used_sym = reader.lookupSymbol("used_from_thin_ar");
  ASSERT_TRUE(used_sym.has_value());
  auto rust_sym = reader.lookupSymbol("rust_mul");
  ASSERT_TRUE(rust_sym.has_value());
  auto asm_sym = reader.lookupSymbol("asm_add_ten");
  ASSERT_TRUE(asm_sym.has_value());

  // Unreferenced thin-archive member MUST NOT be pulled in by reachability BFS
  auto unused_sym = reader.lookupSymbol("unused_archive_fn");
  EXPECT_FALSE(unused_sym.has_value());

  // Verify native ELF kind on asm module
  auto asm_mod = reader.getModule(asm_sym->module_id);
  ASSERT_TRUE(asm_mod.has_value());
  EXPECT_EQ(static_cast<int>(asm_mod->kind),
            static_cast<int>(ManifestModuleKind::NativeElf));

  // Verify constructors are sorted by ascending priority (120 before 150)
  auto ctors = reader.getConstructors();
  EXPECT_GE(ctors.size(), 2u);
  for (size_t i = 1; i < ctors.size(); ++i) {
    EXPECT_TRUE(ctors[i - 1].priority <= ctors[i].priority);
  }

  // Verify custom section discovery for `mysec`
  auto sec_mods = reader.getCustomSectionModules("mysec");
  EXPECT_GE(sec_mods.size(), 2u);

  // Verify external libs & rpaths preserved
  auto ext_libs = reader.getExternalLibs();
  EXPECT_GE(ext_libs.size(), 1u);
  auto rpaths = reader.getRPaths();
  EXPECT_GE(rpaths.size(), 1u);

  // Verify forEachSymbol and collectModulesMatchingPatterns
  size_t sym_iter_count = 0;
  bool saw_rust_mul = false;
  reader.forEachSymbol([&](std::string_view name, ModuleId mod_id, SymbolKind) {
    ++sym_iter_count;
    if (name == "rust_mul" && mod_id == rust_sym->module_id) saw_rust_mul = true;
  });
  EXPECT_EQ(sym_iter_count, reader.symbolCount());
  EXPECT_TRUE(saw_rust_mul);

  const std::unordered_set<ModuleId> candidates = {
      used_sym->module_id, rust_sym->module_id, asm_sym->module_id};
  auto matched_one = reader.collectModulesMatchingPatterns(candidates, {"RUST_MUL"});
  EXPECT_EQ(matched_one.size(), 1u);
  EXPECT_TRUE(matched_one.count(rust_sym->module_id) == 1u);

  // Exclude main's module from candidates -> must not be returned even though symbol matches
  auto matched_filtered = reader.collectModulesMatchingPatterns(candidates, {"main"});
  EXPECT_TRUE(matched_filtered.count(main_sym->module_id) == 0u);

  // Early-exit when all candidates match
  auto matched_all = reader.collectModulesMatchingPatterns(
      candidates, {"used_from_thin", "rust_mul", "asm_add_ten"});
  EXPECT_EQ(matched_all.size(), candidates.size());

  // Empty candidates or empty needles -> empty result
  EXPECT_TRUE(reader.collectModulesMatchingPatterns({}, {"rust_mul"}).empty());
  EXPECT_TRUE(reader.collectModulesMatchingPatterns(candidates, {}).empty());
  EXPECT_TRUE(reader.collectModulesMatchingPatterns(candidates, {""}).empty());

  reader.close();
  fs::remove_all(tmp);
}

}  // namespace

LLVMVM_TEST_MAIN()
