#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "llvm/AsmParser/Parser.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/SourceMgr.h"
#include "llvmvm/core/arena.h"
#include "llvmvm/core/config.h"
#include "llvmvm/hotswap/hotswap_manager.h"
#include "llvmvm/hotswap/metadata_store.h"
#include "llvmvm/hotswap/trampoline_table.h"
#include "llvmvm/interp/interpreter.h"
#include "tests/common/test_harness.h"

namespace {

using namespace llvmvm;
using namespace llvmvm::interp;
using namespace llvmvm::hotswap;

struct BigStruct {
  int64_t a;
  int64_t b;
  int64_t c;
  int64_t d;
};

extern "C" BigStruct native_make_big(int64_t seed) {
  return {seed, seed * 2, seed * 3, seed * 4};
}

extern "C" int64_t native_sum_big(BigStruct s) {
  return s.a + s.b + s.c + s.d;
}

extern "C" int native_invoke_cb(int (*cb)(int, int), int x, int y) {
  return cb(x, y) * 10;
}

static std::unique_ptr<llvm::Module> parseIR(llvm::LLVMContext& ctx,
                                             const char* ir_text) {
  llvm::SMDiagnostic err;
  auto M = llvm::parseAssemblyString(ir_text, err, ctx);
  if (!M) {
    err.print("test_interp", llvm::errs());
  }
  return M;
}

struct InterpFixture {
  VMConfig cfg;
  VMArena arena;
  TrampolineTable trampolines;
  MetadataStore metadata;
  EpochReclaimer reclaimer;
  std::unique_ptr<IRInterpreter> interp;

  InterpFixture() {
    cfg.tier_policy = TierPolicy::Auto;
    cfg.tier0_hot_threshold = 5;
    arena.initialize(64ULL * 1024 * 1024, 8ULL * 1024 * 1024,
                     4ULL * 1024 * 1024);
    trampolines.initialize(&arena);
    interp = std::make_unique<IRInterpreter>(cfg, &trampolines, &metadata,
                                             &reclaimer);
    interp->setSymbolResolver([](std::string_view name) -> void* {
      if (name == "qsort") return reinterpret_cast<void*>(&std::qsort);
      if (name == "snprintf") return reinterpret_cast<void*>(&std::snprintf);
      if (name == "native_make_big")
        return reinterpret_cast<void*>(&native_make_big);
      if (name == "native_sum_big")
        return reinterpret_cast<void*>(&native_sum_big);
      if (name == "native_invoke_cb")
        return reinterpret_cast<void*>(&native_invoke_cb);
      return nullptr;
    });
  }

  void loadIR(const std::string& mod_id, const char* ir_text) {
    auto ctx = std::make_unique<llvm::LLVMContext>();
    auto M = parseIR(*ctx, ir_text);
    ASSERT_NE(M.get(), nullptr);
    auto reg = interp->registerModule(mod_id, std::move(ctx), std::move(M), 1);
    ASSERT_OK(reg);
  }
};

LLVMVM_TEST(IRInterpreter, ArithmeticPhiLoopAndInt128) {
  const char* kIR = R"(
target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"

; Simultaneous phi swap computing Fibonacci(n)
define i64 @fib(i32 %n) {
entry:
  %cmp0 = icmp sle i32 %n, 0
  br i1 %cmp0, label %done, label %loop
loop:
  %i = phi i32 [ 0, %entry ], [ %inext, %loop ]
  %a = phi i64 [ 0, %entry ], [ %b, %loop ]
  %b = phi i64 [ 1, %entry ], [ %ab, %loop ]
  %ab = add i64 %a, %b
  %inext = add i32 %i, 1
  %cond = icmp slt i32 %inext, %n
  br i1 %cond, label %loop, label %exit
exit:
  ret i64 %b
done:
  ret i64 0
}

; i128 multiply-high test: ((a * b) >> 64)
define i64 @mulhi_u64(i64 %a, i64 %b) {
  %a128 = zext i64 %a to i128
  %b128 = zext i64 %b to i128
  %prod = mul i128 %a128, %b128
  %hi = lshr i128 %prod, 64
  %res = trunc i128 %hi to i64
  ret i64 %res
}
)";
  InterpFixture fx;
  fx.loadIR("arith.ll", kIR);

  auto r_fib = fx.interp->callFunction("fib", {InterpValue::makeInt(20, 32)});
  ASSERT_OK(r_fib);
  EXPECT_EQ(r_fib.value().i64, 6765);

  // (1<<40) * (1<<40) = 1<<80 -> >>64 = 1<<16 = 65536
  auto r_hi = fx.interp->callFunction(
      "mulhi_u64", {InterpValue::makeInt(1ULL << 40, 64),
                    InterpValue::makeInt(1ULL << 40, 64)});
  ASSERT_OK(r_hi);
  EXPECT_EQ(r_hi.value().u64, 65536u);
}

LLVMVM_TEST(IRInterpreter, AggregatesVectorsAndGEP) {
  const char* kIR = R"(
target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"

%Pair = type { i32, i64 }

define i64 @test_agg_vec(i32 %x, i64 %y) {
entry:
  %p0 = insertvalue %Pair undef, i32 %x, 0
  %p1 = insertvalue %Pair %p0, i64 %y, 1
  %slot = alloca [2 x %Pair], align 8
  store %Pair %p1, ptr %slot, align 8
  %gep_y = getelementptr inbounds [2 x %Pair], ptr %slot, i64 0, i64 0, i32 1
  %loaded_y = load i64, ptr %gep_y, align 8

  ; SIMD <4 x i32> ops + shufflevector
  %v0 = insertelement <4 x i32> poison, i32 %x, i32 0
  %v1 = insertelement <4 x i32> %v0, i32 10, i32 1
  %v2 = insertelement <4 x i32> %v1, i32 20, i32 2
  %v3 = insertelement <4 x i32> %v2, i32 30, i32 3
  %vrev = shufflevector <4 x i32> %v3, <4 x i32> poison, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %vsum = add <4 x i32> %v3, %vrev
  %e0 = extractelement <4 x i32> %vsum, i32 0
  %e3 = extractelement <4 x i32> %vsum, i32 3
  %esum = add i32 %e0, %e3
  %esum64 = sext i32 %esum to i64
  %total = add i64 %loaded_y, %esum64
  ret i64 %total
}
)";
  InterpFixture fx;
  fx.loadIR("agg_vec.ll", kIR);
  // x=5, y=100 -> v3=<5,10,20,30>, vrev=<30,20,10,5>, vsum=<35,30,30,35>, e0+e3=70, +100 = 170
  auto r = fx.interp->callFunction(
      "test_agg_vec",
      {InterpValue::makeInt(5, 32), InterpValue::makeInt(100, 64)});
  ASSERT_OK(r);
  EXPECT_EQ(r.value().i64, 170);
}

LLVMVM_TEST(IRInterpreter, AtomicsAndIntrinsics) {
  const char* kIR = R"(
target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"

declare {i32, i1} @llvm.sadd.with.overflow.i32(i32, i32)
declare i32 @llvm.ctpop.i32(i32)
declare i32 @llvm.ctlz.i32(i32, i1)
declare i32 @llvm.bswap.i32(i32)
declare void @llvm.memcpy.p0.p0.i64(ptr, ptr, i64, i1)
declare void @llvm.memset.p0.i64(ptr, i8, i64, i1)

define i64 @test_atomics_and_intrinsics() {
entry:
  %a = alloca i64, align 8
  store atomic i64 10, ptr %a seq_cst, align 8
  %old1 = atomicrmw add ptr %a, i64 5 seq_cst, align 8
  %cx_ok = cmpxchg ptr %a, i64 15, i64 40 seq_cst seq_cst, align 8
  %ok_flag = extractvalue {i64, i1} %cx_ok, 1
  %cx_fail = cmpxchg ptr %a, i64 99, i64 1 seq_cst seq_cst, align 8
  %fail_val = extractvalue {i64, i1} %cx_fail, 0
  fence seq_cst

  ; Overflow check: INT32_MAX + 1 overflows!
  %ov = call {i32, i1} @llvm.sadd.with.overflow.i32(i32 2147483647, i32 1)
  %ov_flag = extractvalue {i32, i1} %ov, 1

  ; Bit intrinsics
  %pop = call i32 @llvm.ctpop.i32(i32 255)        ; 8
  %lz = call i32 @llvm.ctlz.i32(i32 1, i1 false)  ; 31
  %bs = call i32 @llvm.bswap.i32(i32 16909060)    ; 0x01020304 -> 0x04030201 = 67305985

  ; Memset + memcpy check
  %buf1 = alloca [4 x i8], align 4
  %buf2 = alloca [4 x i8], align 4
  call void @llvm.memset.p0.i64(ptr %buf1, i8 7, i64 4, i1 false)
  call void @llvm.memcpy.p0.p0.i64(ptr %buf2, ptr %buf1, i64 4, i1 false)
  %b0 = load i8, ptr %buf2, align 1
  %b0_64 = zext i8 %b0 to i64

  %ok64 = zext i1 %ok_flag to i64
  %ov64 = zext i1 %ov_flag to i64
  %pop64 = zext i32 %pop to i64
  %lz64 = zext i32 %lz to i64
  %bs_ok = icmp eq i32 %bs, 67305985
  %bs64 = zext i1 %bs_ok to i64

  ; Expected: old1(10) + fail_val(40) + ok(1) + ov(1) + pop(8) + lz(31) + bs_ok(1) + b0(7) = 99
  %s1 = add i64 %old1, %fail_val
  %s2 = add i64 %s1, %ok64
  %s3 = add i64 %s2, %ov64
  %s4 = add i64 %s3, %pop64
  %s5 = add i64 %s4, %lz64
  %s6 = add i64 %s5, %bs64
  %s7 = add i64 %s6, %b0_64
  ret i64 %s7
}
)";
  InterpFixture fx;
  fx.loadIR("atomics.ll", kIR);
  auto r = fx.interp->callFunction("test_atomics_and_intrinsics", {});
  ASSERT_OK(r);
  EXPECT_EQ(r.value().i64, 99);
}

LLVMVM_TEST(IRInterpreter, NativeQsortCallbackVarargsSretByvalAndTierUp) {
  const char* kIR = R"(
target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"

%BigStruct = type { i64, i64, i64, i64 }

declare void @qsort(ptr, i64, i64, ptr)
declare i32 @snprintf(ptr, i64, ptr, ...)
declare void @native_make_big(ptr sret(%BigStruct), i64)
declare i64 @native_sum_big(ptr byval(%BigStruct))
declare i32 @native_invoke_cb(ptr, i32, i32)

@.fmt = private unnamed_addr constant [11 x i8] c"n=%d s=%ld\00", align 1

; Comparator called FROM native glibc qsort() via libffi closure!
define i32 @cmp_i32(ptr %pa, ptr %pb) {
  %a = load i32, ptr %pa, align 4
  %b = load i32, ptr %pb, align 4
  %lt = icmp slt i32 %a, %b
  %gt = icmp sgt i32 %a, %b
  %r1 = select i1 %gt, i32 1, i32 0
  %r2 = select i1 %lt, i32 -1, i32 %r1
  ret i32 %r2
}

define i32 @cb_add(i32 %x, i32 %y) {
  %s = add i32 %x, %y
  ret i32 %s
}

define i64 @run_ffi_stress(ptr %arr, i64 %count, ptr %out_buf, i64 %out_len) {
entry:
  call void @qsort(ptr %arr, i64 %count, i64 4, ptr @cmp_i32)

  ; sret + byval roundtrip through native C functions
  %big = alloca %BigStruct, align 8
  call void @native_make_big(ptr sret(%BigStruct) %big, i64 7)
  %sum = call i64 @native_sum_big(ptr byval(%BigStruct) %big)

  ; native -> Tier 0 closure callback
  %cb_res = call i32 @native_invoke_cb(ptr @cb_add, i32 3, i32 4)

  ; varargs call to native snprintf
  %written = call i32 (ptr, i64, ptr, ...) @snprintf(ptr %out_buf, i64 %out_len, ptr @.fmt, i32 %cb_res, i64 %sum)
  %w64 = sext i32 %written to i64
  %total = add i64 %sum, %w64
  ret i64 %total
}

define i32 @hot_fn(i32 %x) {
  %r = add i32 %x, 1
  ret i32 %r
}
)";
  InterpFixture fx;
  int tier_up_fired = 0;
  fx.interp->setTierUpCallback(
      [&](std::string_view name, const std::string&) {
        if (name == "hot_fn") ++tier_up_fired;
      });
  fx.loadIR("ffi_stress.ll", kIR);

  int32_t data[6] = {42, -5, 19, 0, 100, 3};
  char out_buf[64] = {0};
  auto r = fx.interp->callFunction(
      "run_ffi_stress",
      {InterpValue::makePointer(data), InterpValue::makeInt(6, 64),
       InterpValue::makePointer(out_buf),
       InterpValue::makeInt(sizeof(out_buf), 64)});
  ASSERT_OK(r);

  // Verify qsort actually sorted using Tier 0 IR comparator!
  EXPECT_EQ(data[0], -5);
  EXPECT_EQ(data[1], 0);
  EXPECT_EQ(data[2], 3);
  EXPECT_EQ(data[3], 19);
  EXPECT_EQ(data[4], 42);
  EXPECT_EQ(data[5], 100);

  // cb_add(3,4)*10 = 70; sum_big(7,14,21,28) = 70 -> "n=70 s=70" (len 9)
  EXPECT_EQ(std::string(out_buf), "n=70 s=70");
  EXPECT_EQ(r.value().i64, 79);

  // Trigger hotness threshold (5) -> TierUpCallback fires
  for (int i = 0; i < 8; ++i) {
    auto hr = fx.interp->callFunction("hot_fn", {InterpValue::makeInt(i, 32)});
    ASSERT_OK(hr);
    EXPECT_EQ(hr.value().i64, i + 1);
  }
  EXPECT_GE(tier_up_fired, 1);
  EXPECT_GT(fx.interp->totalInstructionsExecuted(), 0u);
  EXPECT_GT(fx.interp->totalCallsExecuted(), 0u);
}

}  // namespace

LLVMVM_TEST_MAIN()
