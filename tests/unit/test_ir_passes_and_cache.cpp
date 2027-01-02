#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "llvm/AsmParser/Parser.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Object/ELF.h"
#include "llvm/Object/ELFObjectFile.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/SourceMgr.h"
#include "llvmvm/core/types.h"
#include "llvmvm/ir/loader.h"
#include "llvmvm/ir/passes.h"
#include "llvmvm/jit/object_cache.h"
#include "tests/common/test_harness.h"

namespace {

namespace fs = std::filesystem;
using namespace llvmvm;
using namespace llvmvm::ir;
using namespace llvmvm::jit;

static std::unique_ptr<llvm::Module> parseIR(llvm::LLVMContext& ctx,
                                             const char* ir_text) {
  llvm::SMDiagnostic err;
  auto M = llvm::parseAssemblyString(ir_text, err, ctx);
  if (!M) {
    err.print("test_ir", llvm::errs());
  }
  return M;
}

LLVMVM_TEST(IRPasses, LowerLTOIntrinsicsTypeTestAndCheckedLoad) {
  const char* kIR = R"(
target triple = "x86_64-unknown-linux-gnu"

declare i1 @llvm.type.test(ptr, metadata)
declare i1 @llvm.public.type.test(ptr, metadata)
declare {ptr, i1} @llvm.type.checked.load(ptr, i32, metadata)
declare void @llvm.assume(i1)

define i32 @call_virtual(ptr %vtable, i32 %x) {
entry:
  %t1 = call i1 @llvm.type.test(ptr %vtable, metadata !"_ZTS4Base")
  call void @llvm.assume(i1 %t1)
  %t2 = call i1 @llvm.public.type.test(ptr %vtable, metadata !"_ZTS4Base")
  %chk = call {ptr, i1} @llvm.type.checked.load(ptr %vtable, i32 8, metadata !"_ZTS4Base")
  %fn = extractvalue {ptr, i1} %chk, 0
  %ok = extractvalue {ptr, i1} %chk, 1
  br i1 %ok, label %do_call, label %fail
do_call:
  %res = call i32 %fn(i32 %x)
  ret i32 %res
fail:
  ret i32 -1
}
)";
  llvm::LLVMContext ctx;
  auto M = parseIR(ctx, kIR);
  ASSERT_NE(M.get(), nullptr);

  ASSERT_OK(runLowerLTOIntrinsicsPass(*M));
  EXPECT_FALSE(llvm::verifyModule(*M, &llvm::errs()));

  // Verify no calls to llvm.type.test / llvm.public.type.test / llvm.type.checked.load remain
  for (auto& F : *M) {
    for (auto& BB : F) {
      for (auto& I : BB) {
        if (auto* CI = llvm::dyn_cast<llvm::CallBase>(&I)) {
          if (auto* Callee = CI->getCalledFunction()) {
            auto name = Callee->getName();
            EXPECT_FALSE(name.starts_with("llvm.type.test"));
            EXPECT_FALSE(name.starts_with("llvm.public.type.test"));
            EXPECT_FALSE(name.starts_with("llvm.type.checked.load"));
          }
        }
      }
    }
  }
}

LLVMVM_TEST(IRPasses, HotswapRewriteAndGlobalPreservation) {
  const char* kIR = R"(
target triple = "x86_64-unknown-linux-gnu"

@g_state = global i64 42, align 8
@.str.0 = private unnamed_addr constant [6 x i8] c"hello\00", align 1

define internal i32 @local_cb(i32 %x) {
  %r = add i32 %x, 1
  ret i32 %r
}

define ptr @get_cb() {
  ret ptr @local_cb
}

define i64 @compute(i32 %x) {
  %v = load i64, ptr @g_state, align 8
  %c = call i32 @local_cb(i32 %x)
  %ext = sext i32 %c to i64
  %sum = add i64 %v, %ext
  store i64 %sum, ptr @g_state, align 8
  ret i64 %sum
}
)";
  llvm::LLVMContext ctx;
  auto M1 = parseIR(ctx, kIR);
  ASSERT_NE(M1.get(), nullptr);

  auto meta = extractModuleMetadata(*M1, "obj/test.o#0", "deadbeef");
  EXPECT_EQ(meta.provenance.module_id, "obj/test.o#0");
  EXPECT_GE(meta.symbols.size(), 3u);

  // Generation 1 rewrite: canonical names + $llvmvm_v1 bodies
  HotswapPassOptions opts1;
  opts1.module_id = "obj/test.o#0";
  opts1.generation = 1;
  opts1.rewrite_calls_through_trampolines = true;
  auto rw1 = runHotswapRewritePass(*M1, opts1);
  ASSERT_OK(rw1);
  EXPECT_FALSE(llvm::verifyModule(*M1, &llvm::errs()));

  bool saw_compute = false;
  bool saw_local_cb = false;
  for (const auto& [canon, body] : rw1.value().trampoline_bindings) {
    if (canon == "compute" && body == "compute$llvmvm_v1") saw_compute = true;
    if (canon == "obj/test.o#0::local_cb" &&
        body == "obj/test.o#0::local_cb$llvmvm_v1") {
      saw_local_cb = true;
    }
  }
  EXPECT_TRUE(saw_compute);
  EXPECT_TRUE(saw_local_cb);

  // Generation 2 rewrite: g_state preserved as external decl; .str.0 versioned
  auto M2 = parseIR(ctx, kIR);
  ASSERT_NE(M2.get(), nullptr);
  int64_t live_state = 999;
  HotswapPassOptions opts2;
  opts2.module_id = "obj/test.o#0";
  opts2.generation = 2;
  opts2.preserved_globals["g_state"] = &live_state;
  auto rw2 = runHotswapRewritePass(*M2, opts2);
  ASSERT_OK(rw2);
  EXPECT_FALSE(llvm::verifyModule(*M2, &llvm::errs()));

  auto* gv = M2->getNamedGlobal("g_state");
  ASSERT_NE(gv, nullptr);
  EXPECT_TRUE(gv->isDeclaration());
}

LLVMVM_TEST(IRPasses, ExtractMetadataSkipsCollidedTemplateStructs) {
  const char* kIR = R"(
target triple = "x86_64-unknown-linux-gnu"

%"class.demo::InlinedBox" = type { i64, i64, i64 }
%"class.demo::InlinedBox.1" = type { i64 }
%"class.demo::OpaqueCollision" = type { i64, i64 }
%"class.demo::OpaqueCollision.0" = type opaque
%struct.PlainData = type { i32, i32 }

@g_opaque = external global %"class.demo::OpaqueCollision.0"

define i64 @use_structs(ptr %a, ptr %b, ptr %c, ptr %d) {
  %p1 = getelementptr inbounds %"class.demo::InlinedBox", ptr %a, i32 0, i32 0
  %v1 = load i64, ptr %p1, align 8
  %p2 = getelementptr inbounds %"class.demo::InlinedBox.1", ptr %b, i32 0, i32 0
  %v2 = load i64, ptr %p2, align 8
  %p3 = getelementptr inbounds %"class.demo::OpaqueCollision", ptr %c, i32 0, i32 0
  %v3 = load i64, ptr %p3, align 8
  %p4 = getelementptr inbounds %struct.PlainData, ptr %d, i32 0, i32 0
  %v4 = load i32, ptr %p4, align 4
  %e4 = sext i32 %v4 to i64
  %s1 = add i64 %v1, %v2
  %s2 = add i64 %v3, %e4
  %res = add i64 %s1, %s2
  ret i64 %res
}
)";
  llvm::LLVMContext ctx;
  auto M = parseIR(ctx, kIR);
  ASSERT_NE(M.get(), nullptr);
  // Keep %"class.demo::OpaqueCollision.0" referenced as an identified struct type in the module.
  auto* opaque_ty = llvm::StructType::getTypeByName(ctx, "class.demo::OpaqueCollision.0");
  ASSERT_NE(opaque_ty, nullptr);

  auto meta = extractModuleMetadata(*M, "obj/tpl.o#0", "cafebabe");
  bool saw_plain = false;
  bool saw_box = false;
  bool saw_opaque = false;
  for (const auto& t : meta.types) {
    if (t.type_name == "PlainData") {
      saw_plain = true;
      EXPECT_EQ(t.size_bytes, 8u);
    }
    if (t.type_name == "demo::InlinedBox" || t.type_name == "demo::InlinedBox.1") {
      saw_box = true;
    }
    if (t.type_name == "demo::OpaqueCollision" || t.type_name == "demo::OpaqueCollision.0") {
      saw_opaque = true;
    }
  }
  EXPECT_TRUE(saw_plain);
  EXPECT_FALSE(saw_box);
  EXPECT_FALSE(saw_opaque);
}

LLVMVM_TEST(BitcodeLoader, NormalizeNativeElfShtCrelToRela) {
  fs::path tmp = fs::temp_directory_path() /
                 ("llvmvm_unit_crel_" + std::to_string(getpid()));
  fs::remove_all(tmp);
  fs::create_directories(tmp);

  fs::path asm_src = tmp / "crel_test.S";
  {
    std::ofstream ofs(asm_src);
    ofs << R"(
.text
.globl crel_fn
.type crel_fn, @function
crel_fn:
  movl crel_data(%rip), %eax
  call ext_helper@PLT
  ret
.size crel_fn, .-crel_fn
.data
crel_data:
  .long 77
)";
  }
  fs::path asm_obj = tmp / "crel_test.o";
  const char* home_env = std::getenv("HOME");
  const fs::path home = home_env ? fs::path(home_env) : fs::path(".");
  const char* cr_env = std::getenv("CHROMIUM_SRC");
  const fs::path cr_src =
      (cr_env && *cr_env) ? fs::path(cr_env) : (home / "workspace/chromium/src");
  const fs::path default_clang =
      cr_src / "third_party/llvm-build/Release+Asserts/bin/clang";
  const char* clang_env = std::getenv("LLVMVM_CLANG");
  const std::string clang_bin =
      (clang_env && *clang_env)
          ? std::string(clang_env)
          : (fs::exists(default_clang) ? default_clang.string()
                                       : std::string("clang"));
  std::string cmd = clang_bin +
                    " -fPIC -Wa,--crel,--allow-experimental-crel -c " +
                    asm_src.string() + " -o " + asm_obj.string();
  ASSERT_EQ(std::system(cmd.c_str()), 0);

  auto raw_buf = llvm::MemoryBuffer::getFile(asm_obj.string());
  ASSERT_TRUE(static_cast<bool>(raw_buf));
  EXPECT_EQ(static_cast<int>(
                BitcodeLoader::detectKind((*raw_buf)->getMemBufferRef(),
                                          asm_obj.string())),
            static_cast<int>(InputKind::NativeElf));

  auto norm_res =
      BitcodeLoader::normalizeNativeElfObject((*raw_buf)->getMemBufferRef());
  ASSERT_OK(norm_res);

  auto elf_or_err =
      llvm::object::ELF64LEFile::create(norm_res.value()->getBuffer());
  ASSERT_TRUE(static_cast<bool>(elf_or_err));
  auto secs = elf_or_err->sections();
  ASSERT_TRUE(static_cast<bool>(secs));

  int rela_count = 0;
  int crel_count = 0;
  for (const auto& s : *secs) {
    if (s.sh_type == llvm::ELF::SHT_RELA) ++rela_count;
    if (s.sh_type == llvm::ELF::SHT_CREL) ++crel_count;
  }
  EXPECT_EQ(crel_count, 0);
  EXPECT_GE(rela_count, 1);

  fs::remove_all(tmp);
}

LLVMVM_TEST(ObjectCache, AtomicStoreLookupAndMetaSidecar) {
  fs::path tmp = fs::temp_directory_path() /
                 ("llvmvm_unit_cache_" + std::to_string(getpid()));
  fs::remove_all(tmp);

  ObjectCache cache(tmp.string(), true);
  std::string key = ObjectCache::computeKey("sha256_abc", 0, "x86-64", 1);
  EXPECT_FALSE(key.empty());
  EXPECT_NE(key, ObjectCache::computeKey("sha256_abc", 1, "x86-64", 1));
  EXPECT_NE(key, ObjectCache::computeKey("sha256_abc", 0, "x86-64", 2));

  // Miss on empty cache
  EXPECT_FALSE(cache.lookup(key).has_value());
  EXPECT_EQ(cache.misses(), 1u);

  hotswap::ModuleMetadataExtract meta;
  meta.provenance.module_id = "obj/cache/mod.o#0";
  meta.provenance.source_file = "cache/mod.cc";
  meta.trampoline_bindings.push_back({"foo", "foo$llvmvm_v1"});

  const std::string fake_elf = "\x7f" "ELF_FAKE_OBJECT_PAYLOAD_12345";
  ASSERT_OK(cache.store(key, fake_elf.data(), fake_elf.size(), meta));

  // Verify both .o and .meta sidecar exist on disk
  fs::path subdir = tmp / key.substr(0, 2);
  EXPECT_TRUE(fs::exists(subdir / (key + ".o")));
  EXPECT_TRUE(fs::exists(subdir / (key + ".meta")));

  // Warm hit returns exact object bytes + metadata sidecar
  auto hit = cache.lookup(key);
  ASSERT_TRUE(hit.has_value());
  EXPECT_EQ(cache.hits(), 1u);
  EXPECT_EQ(hit->object_buffer->getBuffer().str(), fake_elf);
  EXPECT_EQ(hit->metadata.provenance.module_id, "obj/cache/mod.o#0");
  ASSERT_EQ(hit->metadata.trampoline_bindings.size(), 1u);
  EXPECT_EQ(hit->metadata.trampoline_bindings[0].first, "foo");

  fs::remove_all(tmp);
}

LLVMVM_TEST(ObjectCache, KeysDifferByOptTag) {
  const std::string sha(64, 'a');
  // Plain levels must keep their keys, or existing caches become useless.
  for (uint8_t opt : {0, 1, 2, 3}) {
    EXPECT_EQ(jit::ObjectCache::computeKey(sha, 1, "x86-64", opt),
              jit::ObjectCache::computeKeyForTag(sha, 1, "x86-64", std::to_string(opt)));
  }
  EXPECT_NE(jit::ObjectCache::computeKey(sha, 1, "x86-64", 2),
            jit::ObjectCache::computeKeyForTag(sha, 1, "x86-64", jit::kPostLinkOptTag));
}

}  // namespace

LLVMVM_TEST_MAIN()
