#include "llvmvm/interp/interpreter.h"

#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <regex>
#include <shared_mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <llvm/ADT/APFloat.h>
#include <llvm/ADT/APInt.h>
#include <llvm/ADT/APSInt.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GetElementPtrTypeIterator.h>
#include <llvm/IR/GlobalAlias.h>
#include <llvm/IR/GlobalIFunc.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/InlineAsm.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Instruction.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Operator.h>
#include <llvm/IR/Type.h>
#include <llvm/Support/raw_ostream.h>

namespace llvmvm::interp {

namespace {

// High bit set so IRInterpreter GenerationResourceHandles never collide with JITEngine handles.
constexpr hotswap::GenerationResourceHandle kInterpHandleTag = 0x8000000000000000ULL;

struct AlignedDeleter {
  void operator()(uint8_t* p) const { std::free(p); }
};
using AlignedMem = std::unique_ptr<uint8_t[], AlignedDeleter>;

AlignedMem allocAlignedZero(size_t size, size_t align) {
  size_t a = std::max<size_t>(align, sizeof(void*));
  if ((a & (a - 1)) != 0) {
    size_t p = sizeof(void*);
    while (p < a) p <<= 1;
    a = p;
  }
  size_t sz = std::max<size_t>(size, 1);
  void* raw = nullptr;
  if (posix_memalign(&raw, a, sz) != 0 || !raw) {
    return nullptr;
  }
  std::memset(raw, 0, sz);
  return AlignedMem(static_cast<uint8_t*>(raw));
}

inline size_t alignUp(size_t v, size_t align) {
  return (v + align - 1) & ~(align - 1);
}

// x86_64 SysV ABI va_list tag (24 bytes).
struct SysVVaList {
  uint32_t gp_offset;
  uint32_t fp_offset;
  uint8_t* overflow_arg_area;
  uint8_t* reg_save_area;
};
static_assert(sizeof(SysVVaList) == 24, "x86_64 SysV va_list must be 24 bytes");

// Exception thrown internally on LLVM `resume` to propagate through nested `invoke` frames.
struct Tier0UnwindException {
  void* exception_obj = nullptr;
  int32_t selector = 1;
  std::exception_ptr cpp_exception;
};

// Striped locks for 16-byte (i128) atomics so we don't require -mcx16 / -latomic.
constexpr size_t kAtomic128Stripes = 64;
std::array<std::mutex, kAtomic128Stripes> g_atomic128_locks;

std::mutex& atomic128LockFor(const void* addr) {
  size_t idx = (reinterpret_cast<uintptr_t>(addr) >> 4) & (kAtomic128Stripes - 1);
  return g_atomic128_locks[idx];
}

int toGccMemOrder(llvm::AtomicOrdering ord) {
  switch (ord) {
    case llvm::AtomicOrdering::NotAtomic:
    case llvm::AtomicOrdering::Unordered:
    case llvm::AtomicOrdering::Monotonic:
      return __ATOMIC_RELAXED;
    case llvm::AtomicOrdering::Acquire:
      return __ATOMIC_ACQUIRE;
    case llvm::AtomicOrdering::Release:
      return __ATOMIC_RELEASE;
    case llvm::AtomicOrdering::AcquireRelease:
      return __ATOMIC_ACQ_REL;
    case llvm::AtomicOrdering::SequentiallyConsistent:
      return __ATOMIC_SEQ_CST;
  }
  return __ATOMIC_SEQ_CST;
}

int toGccLoadOrder(llvm::AtomicOrdering ord) {
  switch (ord) {
    case llvm::AtomicOrdering::Acquire:
    case llvm::AtomicOrdering::AcquireRelease:
      return __ATOMIC_ACQUIRE;
    case llvm::AtomicOrdering::SequentiallyConsistent:
      return __ATOMIC_SEQ_CST;
    default:
      return __ATOMIC_RELAXED;
  }
}

int toGccStoreOrder(llvm::AtomicOrdering ord) {
  switch (ord) {
    case llvm::AtomicOrdering::Release:
    case llvm::AtomicOrdering::AcquireRelease:
      return __ATOMIC_RELEASE;
    case llvm::AtomicOrdering::SequentiallyConsistent:
      return __ATOMIC_SEQ_CST;
    default:
      return __ATOMIC_RELAXED;
  }
}

int toGccFailureOrder(llvm::AtomicOrdering fail_ord, llvm::AtomicOrdering succ_ord) {
  int f = toGccLoadOrder(fail_ord);
  int s = toGccMemOrder(succ_ord);
  if (f == __ATOMIC_SEQ_CST && s != __ATOMIC_SEQ_CST) {
    f = (s == __ATOMIC_ACQUIRE || s == __ATOMIC_ACQ_REL) ? __ATOMIC_ACQUIRE : __ATOMIC_RELAXED;
  } else if (f == __ATOMIC_ACQUIRE && (s == __ATOMIC_RELAXED || s == __ATOMIC_RELEASE)) {
    f = __ATOMIC_RELAXED;
  }
  return f;
}

std::memory_order toStdMemOrder(llvm::AtomicOrdering ord) {
  switch (ord) {
    case llvm::AtomicOrdering::NotAtomic:
    case llvm::AtomicOrdering::Unordered:
    case llvm::AtomicOrdering::Monotonic:
      return std::memory_order_relaxed;
    case llvm::AtomicOrdering::Acquire:
      return std::memory_order_acquire;
    case llvm::AtomicOrdering::Release:
      return std::memory_order_release;
    case llvm::AtomicOrdering::AcquireRelease:
      return std::memory_order_acq_rel;
    case llvm::AtomicOrdering::SequentiallyConsistent:
      return std::memory_order_seq_cst;
  }
  return std::memory_order_seq_cst;
}

// Strips trailing `$llvmvm_v<N>` version suffix if HotswapRewritePass ran prior to registration.
std::string stripVersionSuffix(std::string_view name) {
  constexpr std::string_view kMarker = "$llvmvm_v";
  size_t pos = name.rfind(kMarker);
  if (pos == std::string_view::npos) return std::string(name);
  size_t digits = pos + kMarker.size();
  if (digits >= name.size()) return std::string(name);
  for (size_t i = digits; i < name.size(); ++i) {
    if (name[i] < '0' || name[i] > '9') return std::string(name);
  }
  return std::string(name.substr(0, pos));
}

bool functionHasInlineAsm(const llvm::Function& F) {
  for (const auto& BB : F) {
    for (const auto& I : BB) {
      if (const auto* CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
        if (llvm::isa<llvm::InlineAsm>(CB->getCalledOperand())) {
          return true;
        }
      }
    }
  }
  return false;
}

// Per-TLS-variable descriptor (each thread gets its own isolated host allocation).
struct TlsDescriptor {
  uint64_t id = 0;
  size_t size = 0;
  size_t align = 16;
  std::vector<uint8_t> init_bytes;
};

void* getThreadLocalAddr(const TlsDescriptor& desc) {
  thread_local std::unordered_map<uint64_t, AlignedMem> tl_vars;
  auto it = tl_vars.find(desc.id);
  if (it != tl_vars.end()) {
    return it->second.get();
  }
  AlignedMem mem = allocAlignedZero(desc.size, desc.align);
  if (!mem) return nullptr;
  if (!desc.init_bytes.empty()) {
    std::memcpy(mem.get(), desc.init_bytes.data(), std::min(desc.size, desc.init_bytes.size()));
  }
  void* ptr = mem.get();
  tl_vars.emplace(desc.id, std::move(mem));
  return ptr;
}

struct LoadedModule;

struct FunctionEntry {
  std::shared_ptr<LoadedModule> module;
  const llvm::Function* fn = nullptr;
  std::string canonical_name;
  std::string llvm_name;
  hotswap::GenerationResourceHandle resource_handle = hotswap::kInvalidResourceHandle;
  void* closure_ptr = nullptr;
  bool has_inline_asm = false;
  std::atomic<uint64_t> call_count{0};
  std::atomic<bool> tier_up_requested{false};
};

struct LoadedModule {
  std::string module_id;
  GenerationId generation = 1;
  hotswap::GenerationResourceHandle resource_handle = hotswap::kInvalidResourceHandle;
  std::unique_ptr<llvm::LLVMContext> ctx;
  std::unique_ptr<llvm::Module> mod;
  std::vector<AlignedMem> owned_globals;
  std::unordered_map<const llvm::GlobalVariable*, void*> global_addrs;
  std::unordered_map<const llvm::GlobalVariable*, TlsDescriptor> tls_vars;
  std::unordered_map<const llvm::Function*, std::shared_ptr<FunctionEntry>> local_funcs;
  std::vector<void*> owned_closures;
  FFIBridge* ffi_bridge = nullptr;
  std::atomic<uint32_t> active_frames{0};

  ~LoadedModule() {
    if (ffi_bridge) {
      for (void* c : owned_closures) {
        ffi_bridge->destroyClosure(c);
      }
    }
    owned_closures.clear();
    local_funcs.clear();
    // Ensure Module is destroyed before LLVMContext.
    mod.reset();
    ctx.reset();
  }
};

// Frame-local execution context (allocated entirely on executing thread's stack).
struct ExecFrame {
  std::shared_ptr<LoadedModule> mod;
  const llvm::Function* fn = nullptr;
  const llvm::DataLayout* dl = nullptr;
  std::unordered_map<const llvm::Value*, InterpValue> values;
  std::vector<AlignedMem> allocas;
  // Variadic argument state for x86_64 SysV va_start / va_arg.
  AlignedMem va_overflow_buf;
  AlignedMem va_reg_save_buf;
  // Active exception caught by `invoke` for `landingpad` / `resume`.
  bool has_active_exception = false;
  Tier0UnwindException active_exception;
  bool trace_enabled = false;
};

// Computes scalar binary operation for integer or floating-point types.
Result<InterpValue> evalScalarBinaryOp(unsigned opcode,
                                       const InterpValue& lhs,
                                       const InterpValue& rhs,
                                       const llvm::Type* ty) {
  if (ty->isIntegerTy()) {
    const unsigned bits = ty->getIntegerBitWidth();
    if (bits <= 64) {
      const uint64_t mask = (bits == 64) ? ~0ULL : ((1ULL << bits) - 1ULL);
      const uint64_t a = lhs.asU64() & mask;
      const uint64_t b = rhs.asU64() & mask;
      const int64_t sa = lhs.asS64();
      const int64_t sb = rhs.asS64();
      uint64_t res = 0;
      switch (opcode) {
        case llvm::Instruction::Add:
          res = (a + b) & mask;
          break;
        case llvm::Instruction::Sub:
          res = (a - b) & mask;
          break;
        case llvm::Instruction::Mul:
          res = (a * b) & mask;
          break;
        case llvm::Instruction::UDiv:
          if (b == 0) return Error::make(ErrorCode::InterpError, "Unsigned integer division by zero");
          res = a / b;
          break;
        case llvm::Instruction::SDiv:
          if (sb == 0) return Error::make(ErrorCode::InterpError, "Signed integer division by zero");
          if (bits == 64 && sa == std::numeric_limits<int64_t>::min() && sb == -1) {
            res = static_cast<uint64_t>(sa);
          } else {
            res = static_cast<uint64_t>(sa / sb) & mask;
          }
          break;
        case llvm::Instruction::URem:
          if (b == 0) return Error::make(ErrorCode::InterpError, "Unsigned integer remainder by zero");
          res = a % b;
          break;
        case llvm::Instruction::SRem:
          if (sb == 0) return Error::make(ErrorCode::InterpError, "Signed integer remainder by zero");
          if (bits == 64 && sa == std::numeric_limits<int64_t>::min() && sb == -1) {
            res = 0;
          } else {
            res = static_cast<uint64_t>(sa % sb) & mask;
          }
          break;
        case llvm::Instruction::Shl:
          res = (b >= bits) ? 0 : ((a << b) & mask);
          break;
        case llvm::Instruction::LShr:
          res = (b >= bits) ? 0 : (a >> b);
          break;
        case llvm::Instruction::AShr:
          if (b >= bits) {
            res = (sa < 0) ? mask : 0;
          } else {
            res = static_cast<uint64_t>(sa >> b) & mask;
          }
          break;
        case llvm::Instruction::And:
          res = (a & b) & mask;
          break;
        case llvm::Instruction::Or:
          res = (a | b) & mask;
          break;
        case llvm::Instruction::Xor:
          res = (a ^ b) & mask;
          break;
        default:
          return Error::make(ErrorCode::Unsupported, "Unsupported integer binary opcode");
      }
      return InterpValue::makeInt(res, bits);
    }

    // Arbitrary-width APInt path (>64 bits, e.g. i128, i256)
    llvm::APInt a = lhs.toAPInt(bits);
    llvm::APInt b = rhs.toAPInt(bits);
    llvm::APInt res(bits, 0);
    switch (opcode) {
      case llvm::Instruction::Add: res = a + b; break;
      case llvm::Instruction::Sub: res = a - b; break;
      case llvm::Instruction::Mul: res = a * b; break;
      case llvm::Instruction::UDiv:
        if (b.isZero()) return Error::make(ErrorCode::InterpError, "APInt udiv by zero");
        res = a.udiv(b);
        break;
      case llvm::Instruction::SDiv:
        if (b.isZero()) return Error::make(ErrorCode::InterpError, "APInt sdiv by zero");
        res = a.sdiv(b);
        break;
      case llvm::Instruction::URem:
        if (b.isZero()) return Error::make(ErrorCode::InterpError, "APInt urem by zero");
        res = a.urem(b);
        break;
      case llvm::Instruction::SRem:
        if (b.isZero()) return Error::make(ErrorCode::InterpError, "APInt srem by zero");
        res = a.srem(b);
        break;
      case llvm::Instruction::Shl:
        res = b.uge(bits) ? llvm::APInt(bits, 0) : a.shl(b);
        break;
      case llvm::Instruction::LShr:
        res = b.uge(bits) ? llvm::APInt(bits, 0) : a.lshr(b);
        break;
      case llvm::Instruction::AShr:
        res = b.uge(bits) ? (a.isNegative() ? llvm::APInt::getAllOnes(bits) : llvm::APInt(bits, 0))
                          : a.ashr(b);
        break;
      case llvm::Instruction::And: res = a & b; break;
      case llvm::Instruction::Or:  res = a | b; break;
      case llvm::Instruction::Xor: res = a ^ b; break;
      default:
        return Error::make(ErrorCode::Unsupported, "Unsupported APInt binary opcode");
    }
    return InterpValue::makeAPInt(res);
  }

  // Floating-point fast paths for float/double, APFloat for half/bfloat/x86_fp80/fp128
  if (ty->isFloatTy()) {
    float a = lhs.f32, b = rhs.f32;
    switch (opcode) {
      case llvm::Instruction::FAdd: return InterpValue::makeFloat(a + b);
      case llvm::Instruction::FSub: return InterpValue::makeFloat(a - b);
      case llvm::Instruction::FMul: return InterpValue::makeFloat(a * b);
      case llvm::Instruction::FDiv: return InterpValue::makeFloat(a / b);
      case llvm::Instruction::FRem: return InterpValue::makeFloat(std::fmod(a, b));
      default: break;
    }
  }
  if (ty->isDoubleTy()) {
    double a = lhs.f64, b = rhs.f64;
    switch (opcode) {
      case llvm::Instruction::FAdd: return InterpValue::makeDouble(a + b);
      case llvm::Instruction::FSub: return InterpValue::makeDouble(a - b);
      case llvm::Instruction::FMul: return InterpValue::makeDouble(a * b);
      case llvm::Instruction::FDiv: return InterpValue::makeDouble(a / b);
      case llvm::Instruction::FRem: return InterpValue::makeDouble(std::fmod(a, b));
      default: break;
    }
  }
  if (ty->isFloatingPointTy()) {
    llvm::APFloat a = lhs.toAPFloat(ty);
    llvm::APFloat b = rhs.toAPFloat(ty);
    switch (opcode) {
      case llvm::Instruction::FAdd:
        a.add(b, llvm::APFloat::rmNearestTiesToEven);
        break;
      case llvm::Instruction::FSub:
        a.subtract(b, llvm::APFloat::rmNearestTiesToEven);
        break;
      case llvm::Instruction::FMul:
        a.multiply(b, llvm::APFloat::rmNearestTiesToEven);
        break;
      case llvm::Instruction::FDiv:
        a.divide(b, llvm::APFloat::rmNearestTiesToEven);
        break;
      case llvm::Instruction::FRem:
        a.mod(b);
        break;
      default:
        return Error::make(ErrorCode::Unsupported, "Unsupported FP binary opcode");
    }
    return InterpValue::makeAPFloat(a, ty);
  }
  return Error::make(ErrorCode::Unsupported, "Unsupported binary op type");
}

Result<InterpValue> evalBinaryOp(unsigned opcode,
                                 const InterpValue& lhs,
                                 const InterpValue& rhs,
                                 const llvm::Type* ty,
                                 const llvm::DataLayout& dl) {
  if (const auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(ty)) {
    const uint64_t n = vt->getNumElements();
    llvm::Type* et = vt->getElementType();
    InterpValue out = InterpValue::makeZero(vt, dl);
    for (uint64_t i = 0; i < n; ++i) {
      auto ev = evalScalarBinaryOp(opcode,
                                   extractVectorElement(lhs, vt, i, dl),
                                   extractVectorElement(rhs, vt, i, dl),
                                   et);
      if (!ev.ok()) return ev.error();
      out = insertVectorElement(out, ev.value(), vt, i, dl);
    }
    return out;
  }
  return evalScalarBinaryOp(opcode, lhs, rhs, ty);
}

bool evalScalarICmp(llvm::CmpInst::Predicate pred,
                    const InterpValue& lhs,
                    const InterpValue& rhs,
                    const llvm::Type* op_ty) {
  if (op_ty->isPointerTy()) {
    uintptr_t a = reinterpret_cast<uintptr_t>(lhs.ptr);
    uintptr_t b = reinterpret_cast<uintptr_t>(rhs.ptr);
    intptr_t sa = static_cast<intptr_t>(a);
    intptr_t sb = static_cast<intptr_t>(b);
    switch (pred) {
      case llvm::CmpInst::ICMP_EQ:  return a == b;
      case llvm::CmpInst::ICMP_NE:  return a != b;
      case llvm::CmpInst::ICMP_UGT: return a > b;
      case llvm::CmpInst::ICMP_UGE: return a >= b;
      case llvm::CmpInst::ICMP_ULT: return a < b;
      case llvm::CmpInst::ICMP_ULE: return a <= b;
      case llvm::CmpInst::ICMP_SGT: return sa > sb;
      case llvm::CmpInst::ICMP_SGE: return sa >= sb;
      case llvm::CmpInst::ICMP_SLT: return sa < sb;
      case llvm::CmpInst::ICMP_SLE: return sa <= sb;
      default: return false;
    }
  }
  const unsigned bits = op_ty->getIntegerBitWidth();
  if (bits <= 64) {
    const uint64_t mask = (bits == 64) ? ~0ULL : ((1ULL << bits) - 1ULL);
    const uint64_t a = lhs.asU64() & mask;
    const uint64_t b = rhs.asU64() & mask;
    const int64_t sa = lhs.asS64();
    const int64_t sb = rhs.asS64();
    switch (pred) {
      case llvm::CmpInst::ICMP_EQ:  return a == b;
      case llvm::CmpInst::ICMP_NE:  return a != b;
      case llvm::CmpInst::ICMP_UGT: return a > b;
      case llvm::CmpInst::ICMP_UGE: return a >= b;
      case llvm::CmpInst::ICMP_ULT: return a < b;
      case llvm::CmpInst::ICMP_ULE: return a <= b;
      case llvm::CmpInst::ICMP_SGT: return sa > sb;
      case llvm::CmpInst::ICMP_SGE: return sa >= sb;
      case llvm::CmpInst::ICMP_SLT: return sa < sb;
      case llvm::CmpInst::ICMP_SLE: return sa <= sb;
      default: return false;
    }
  }
  llvm::APInt a = lhs.toAPInt(bits);
  llvm::APInt b = rhs.toAPInt(bits);
  switch (pred) {
    case llvm::CmpInst::ICMP_EQ:  return a.eq(b);
    case llvm::CmpInst::ICMP_NE:  return a.ne(b);
    case llvm::CmpInst::ICMP_UGT: return a.ugt(b);
    case llvm::CmpInst::ICMP_UGE: return a.uge(b);
    case llvm::CmpInst::ICMP_ULT: return a.ult(b);
    case llvm::CmpInst::ICMP_ULE: return a.ule(b);
    case llvm::CmpInst::ICMP_SGT: return a.sgt(b);
    case llvm::CmpInst::ICMP_SGE: return a.sge(b);
    case llvm::CmpInst::ICMP_SLT: return a.slt(b);
    case llvm::CmpInst::ICMP_SLE: return a.sle(b);
    default: return false;
  }
}

bool evalScalarFCmp(llvm::CmpInst::Predicate pred,
                    const InterpValue& lhs,
                    const InterpValue& rhs,
                    const llvm::Type* op_ty) {
  auto compareDouble = [&](double a, double b) -> bool {
    const bool uno = std::isnan(a) || std::isnan(b);
    switch (pred) {
      case llvm::CmpInst::FCMP_FALSE: return false;
      case llvm::CmpInst::FCMP_TRUE:  return true;
      case llvm::CmpInst::FCMP_ORD:   return !uno;
      case llvm::CmpInst::FCMP_UNO:   return uno;
      case llvm::CmpInst::FCMP_OEQ:   return !uno && a == b;
      case llvm::CmpInst::FCMP_OGT:   return !uno && a > b;
      case llvm::CmpInst::FCMP_OGE:   return !uno && a >= b;
      case llvm::CmpInst::FCMP_OLT:   return !uno && a < b;
      case llvm::CmpInst::FCMP_OLE:   return !uno && a <= b;
      case llvm::CmpInst::FCMP_ONE:   return !uno && a != b;
      case llvm::CmpInst::FCMP_UEQ:   return uno || a == b;
      case llvm::CmpInst::FCMP_UGT:   return uno || a > b;
      case llvm::CmpInst::FCMP_UGE:   return uno || a >= b;
      case llvm::CmpInst::FCMP_ULT:   return uno || a < b;
      case llvm::CmpInst::FCMP_ULE:   return uno || a <= b;
      case llvm::CmpInst::FCMP_UNE:   return uno || a != b;
      default: return false;
    }
  };
  if (op_ty->isFloatTy()) return compareDouble(lhs.f32, rhs.f32);
  if (op_ty->isDoubleTy()) return compareDouble(lhs.f64, rhs.f64);

  llvm::APFloat a = lhs.toAPFloat(op_ty);
  llvm::APFloat b = rhs.toAPFloat(op_ty);
  auto cmp = a.compare(b);
  const bool uno = (cmp == llvm::APFloat::cmpUnordered);
  switch (pred) {
    case llvm::CmpInst::FCMP_FALSE: return false;
    case llvm::CmpInst::FCMP_TRUE:  return true;
    case llvm::CmpInst::FCMP_ORD:   return !uno;
    case llvm::CmpInst::FCMP_UNO:   return uno;
    case llvm::CmpInst::FCMP_OEQ:   return cmp == llvm::APFloat::cmpEqual;
    case llvm::CmpInst::FCMP_OGT:   return cmp == llvm::APFloat::cmpGreaterThan;
    case llvm::CmpInst::FCMP_OGE:
      return cmp == llvm::APFloat::cmpGreaterThan || cmp == llvm::APFloat::cmpEqual;
    case llvm::CmpInst::FCMP_OLT:   return cmp == llvm::APFloat::cmpLessThan;
    case llvm::CmpInst::FCMP_OLE:
      return cmp == llvm::APFloat::cmpLessThan || cmp == llvm::APFloat::cmpEqual;
    case llvm::CmpInst::FCMP_ONE:
      return cmp == llvm::APFloat::cmpLessThan || cmp == llvm::APFloat::cmpGreaterThan;
    case llvm::CmpInst::FCMP_UEQ:   return uno || cmp == llvm::APFloat::cmpEqual;
    case llvm::CmpInst::FCMP_UGT:   return uno || cmp == llvm::APFloat::cmpGreaterThan;
    case llvm::CmpInst::FCMP_UGE:   return uno || cmp != llvm::APFloat::cmpLessThan;
    case llvm::CmpInst::FCMP_ULT:   return uno || cmp == llvm::APFloat::cmpLessThan;
    case llvm::CmpInst::FCMP_ULE:   return uno || cmp != llvm::APFloat::cmpGreaterThan;
    case llvm::CmpInst::FCMP_UNE:   return uno || cmp != llvm::APFloat::cmpEqual;
    default: return false;
  }
}

InterpValue evalICmp(llvm::CmpInst::Predicate pred,
                     const InterpValue& lhs,
                     const InterpValue& rhs,
                     const llvm::Type* op_ty,
                     const llvm::Type* res_ty,
                     const llvm::DataLayout& dl) {
  if (const auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(op_ty)) {
    const auto* rvt = llvm::cast<llvm::FixedVectorType>(res_ty);
    const uint64_t n = vt->getNumElements();
    llvm::Type* et = vt->getElementType();
    InterpValue out = InterpValue::makeZero(rvt, dl);
    for (uint64_t i = 0; i < n; ++i) {
      bool b = evalScalarICmp(pred,
                              extractVectorElement(lhs, vt, i, dl),
                              extractVectorElement(rhs, vt, i, dl),
                              et);
      out = insertVectorElement(out, InterpValue::makeInt(b ? 1 : 0, 1), rvt, i, dl);
    }
    return out;
  }
  return InterpValue::makeInt(evalScalarICmp(pred, lhs, rhs, op_ty) ? 1 : 0, 1);
}

InterpValue evalFCmp(llvm::CmpInst::Predicate pred,
                     const InterpValue& lhs,
                     const InterpValue& rhs,
                     const llvm::Type* op_ty,
                     const llvm::Type* res_ty,
                     const llvm::DataLayout& dl) {
  if (const auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(op_ty)) {
    const auto* rvt = llvm::cast<llvm::FixedVectorType>(res_ty);
    const uint64_t n = vt->getNumElements();
    llvm::Type* et = vt->getElementType();
    InterpValue out = InterpValue::makeZero(rvt, dl);
    for (uint64_t i = 0; i < n; ++i) {
      bool b = evalScalarFCmp(pred,
                              extractVectorElement(lhs, vt, i, dl),
                              extractVectorElement(rhs, vt, i, dl),
                              et);
      out = insertVectorElement(out, InterpValue::makeInt(b ? 1 : 0, 1), rvt, i, dl);
    }
    return out;
  }
  return InterpValue::makeInt(evalScalarFCmp(pred, lhs, rhs, op_ty) ? 1 : 0, 1);
}

Result<InterpValue> evalScalarCast(unsigned opcode,
                                   const InterpValue& val,
                                   const llvm::Type* src_ty,
                                   const llvm::Type* dst_ty,
                                   const llvm::DataLayout& dl) {
  switch (opcode) {
    case llvm::Instruction::Trunc: {
      const unsigned dbits = dst_ty->getIntegerBitWidth();
      if (dbits <= 64 && src_ty->getIntegerBitWidth() <= 64) {
        return InterpValue::makeInt(val.asU64(), dbits);
      }
      return InterpValue::makeAPInt(val.toAPInt(src_ty->getIntegerBitWidth()).trunc(dbits));
    }
    case llvm::Instruction::ZExt: {
      const unsigned sbits = src_ty->getIntegerBitWidth();
      const unsigned dbits = dst_ty->getIntegerBitWidth();
      if (dbits <= 64) {
        uint64_t mask = (sbits == 64) ? ~0ULL : ((1ULL << sbits) - 1ULL);
        return InterpValue::makeInt(val.asU64() & mask, dbits);
      }
      return InterpValue::makeAPInt(val.toAPInt(sbits).zext(dbits));
    }
    case llvm::Instruction::SExt: {
      const unsigned sbits = src_ty->getIntegerBitWidth();
      const unsigned dbits = dst_ty->getIntegerBitWidth();
      if (dbits <= 64) {
        return InterpValue::makeInt(static_cast<uint64_t>(val.asS64()), dbits);
      }
      return InterpValue::makeAPInt(val.toAPInt(sbits).sext(dbits));
    }
    case llvm::Instruction::FPTrunc:
    case llvm::Instruction::FPExt: {
      if (src_ty->isFloatTy() && dst_ty->isDoubleTy()) {
        return InterpValue::makeDouble(static_cast<double>(val.f32));
      }
      if (src_ty->isDoubleTy() && dst_ty->isFloatTy()) {
        return InterpValue::makeFloat(static_cast<float>(val.f64));
      }
      llvm::APFloat ap = val.toAPFloat(src_ty);
      bool loses_info = false;
      ap.convert(dst_ty->getFltSemantics(), llvm::APFloat::rmNearestTiesToEven, &loses_info);
      return InterpValue::makeAPFloat(ap, dst_ty);
    }
    case llvm::Instruction::FPToUI: {
      const unsigned dbits = dst_ty->getIntegerBitWidth();
      llvm::APFloat ap = val.toAPFloat(src_ty);
      llvm::APSInt out(dbits, /*isUnsigned=*/true);
      bool is_exact = false;
      ap.convertToInteger(out, llvm::APFloat::rmTowardZero, &is_exact);
      return InterpValue::makeAPInt(out);
    }
    case llvm::Instruction::FPToSI: {
      const unsigned dbits = dst_ty->getIntegerBitWidth();
      llvm::APFloat ap = val.toAPFloat(src_ty);
      llvm::APSInt out(dbits, /*isUnsigned=*/false);
      bool is_exact = false;
      ap.convertToInteger(out, llvm::APFloat::rmTowardZero, &is_exact);
      return InterpValue::makeAPInt(out);
    }
    case llvm::Instruction::UIToFP: {
      const unsigned sbits = src_ty->getIntegerBitWidth();
      if (sbits <= 64 && dst_ty->isFloatTy()) {
        return InterpValue::makeFloat(static_cast<float>(val.asU64()));
      }
      if (sbits <= 64 && dst_ty->isDoubleTy()) {
        return InterpValue::makeDouble(static_cast<double>(val.asU64()));
      }
      llvm::APFloat ap(dst_ty->getFltSemantics());
      ap.convertFromAPInt(val.toAPInt(sbits), /*IsSigned=*/false,
                          llvm::APFloat::rmNearestTiesToEven);
      return InterpValue::makeAPFloat(ap, dst_ty);
    }
    case llvm::Instruction::SIToFP: {
      const unsigned sbits = src_ty->getIntegerBitWidth();
      if (sbits <= 64 && dst_ty->isFloatTy()) {
        return InterpValue::makeFloat(static_cast<float>(val.asS64()));
      }
      if (sbits <= 64 && dst_ty->isDoubleTy()) {
        return InterpValue::makeDouble(static_cast<double>(val.asS64()));
      }
      llvm::APFloat ap(dst_ty->getFltSemantics());
      ap.convertFromAPInt(val.toAPInt(sbits), /*IsSigned=*/true,
                          llvm::APFloat::rmNearestTiesToEven);
      return InterpValue::makeAPFloat(ap, dst_ty);
    }
    case llvm::Instruction::PtrToInt:
    case llvm::Instruction::PtrToAddr: {
      const unsigned dbits = dst_ty->getIntegerBitWidth();
      const uintptr_t addr = reinterpret_cast<uintptr_t>(val.ptr);
      if (dbits <= 64) {
        return InterpValue::makeInt(static_cast<uint64_t>(addr), dbits);
      }
      llvm::APInt ap(64, static_cast<uint64_t>(addr), false);
      return InterpValue::makeAPInt(ap.zext(dbits));
    }
    case llvm::Instruction::IntToPtr: {
      return InterpValue::makePointer(reinterpret_cast<void*>(static_cast<uintptr_t>(val.asU64())));
    }
    case llvm::Instruction::AddrSpaceCast: {
      return InterpValue::makePointer(val.ptr);
    }
    case llvm::Instruction::BitCast: {
      return bitcastValue(val, src_ty, dst_ty, dl);
    }
    default:
      return Error::make(ErrorCode::Unsupported, "Unsupported cast opcode");
  }
}

Result<InterpValue> evalCastOp(unsigned opcode,
                               const InterpValue& val,
                               const llvm::Type* src_ty,
                               const llvm::Type* dst_ty,
                               const llvm::DataLayout& dl) {
  if (opcode == llvm::Instruction::BitCast) {
    return bitcastValue(val, src_ty, dst_ty, dl);
  }
  if (const auto* svt = llvm::dyn_cast<llvm::FixedVectorType>(src_ty)) {
    const auto* dvt = llvm::cast<llvm::FixedVectorType>(dst_ty);
    const uint64_t n = svt->getNumElements();
    llvm::Type* set = svt->getElementType();
    llvm::Type* det = dvt->getElementType();
    InterpValue out = InterpValue::makeZero(dvt, dl);
    for (uint64_t i = 0; i < n; ++i) {
      auto ev = evalScalarCast(opcode, extractVectorElement(val, svt, i, dl), set, det, dl);
      if (!ev.ok()) return ev.error();
      out = insertVectorElement(out, ev.value(), dvt, i, dl);
    }
    return out;
  }
  return evalScalarCast(opcode, val, src_ty, dst_ty, dl);
}

// Computes single scalar GEP address given base pointer and index values.
void* computeScalarGEP(void* base_ptr,
                       llvm::Type* source_elem_ty,
                       const std::vector<int64_t>& indices,
                       const llvm::DataLayout& dl) {
  int64_t byte_offset = 0;
  llvm::Type* cur_ty = source_elem_ty;
  for (size_t i = 0; i < indices.size(); ++i) {
    const int64_t idx = indices[i];
    if (i == 0) {
      int64_t stride = static_cast<int64_t>(dl.getTypeAllocSize(cur_ty).getFixedValue());
      byte_offset += idx * stride;
    } else if (auto* st = llvm::dyn_cast<llvm::StructType>(cur_ty)) {
      const llvm::StructLayout* sl = dl.getStructLayout(st);
      byte_offset += static_cast<int64_t>(sl->getElementOffset(static_cast<unsigned>(idx)));
      cur_ty = st->getElementType(static_cast<unsigned>(idx));
    } else if (auto* at = llvm::dyn_cast<llvm::ArrayType>(cur_ty)) {
      cur_ty = at->getElementType();
      int64_t stride = static_cast<int64_t>(dl.getTypeAllocSize(cur_ty).getFixedValue());
      byte_offset += idx * stride;
    } else if (auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(cur_ty)) {
      cur_ty = vt->getElementType();
      int64_t stride = static_cast<int64_t>(dl.getTypeAllocSize(cur_ty).getFixedValue());
      byte_offset += idx * stride;
    } else {
      int64_t stride = static_cast<int64_t>(dl.getTypeAllocSize(cur_ty).getFixedValue());
      byte_offset += idx * stride;
    }
  }
  return reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(base_ptr) +
                                 static_cast<uintptr_t>(byte_offset));
}

// Helper for volatile scalar/aggregate loads & stores.
InterpValue volatileLoad(const llvm::Type* ty, const void* addr, const llvm::DataLayout& dl) {
  const size_t sz = static_cast<size_t>(
      dl.getTypeStoreSize(const_cast<llvm::Type*>(ty)).getFixedValue());
  if (sz == 1) {
    uint8_t v = *reinterpret_cast<const volatile uint8_t*>(addr);
    return rawBytesToValue(ty, &v, 1, dl);
  }
  if (sz == 2) {
    uint16_t v = *reinterpret_cast<const volatile uint16_t*>(addr);
    return rawBytesToValue(ty, reinterpret_cast<const uint8_t*>(&v), 2, dl);
  }
  if (sz == 4) {
    uint32_t v = *reinterpret_cast<const volatile uint32_t*>(addr);
    return rawBytesToValue(ty, reinterpret_cast<const uint8_t*>(&v), 4, dl);
  }
  if (sz == 8) {
    uint64_t v = *reinterpret_cast<const volatile uint64_t*>(addr);
    return rawBytesToValue(ty, reinterpret_cast<const uint8_t*>(&v), 8, dl);
  }
  std::vector<uint8_t> buf(sz);
  const auto* p = reinterpret_cast<const volatile uint8_t*>(addr);
  for (size_t i = 0; i < sz; ++i) buf[i] = p[i];
  return rawBytesToValue(ty, buf.data(), sz, dl);
}

void volatileStore(const InterpValue& val,
                   const llvm::Type* ty,
                   void* addr,
                   const llvm::DataLayout& dl) {
  std::vector<uint8_t> raw = valueToRawBytes(val, ty, dl);
  const size_t sz = static_cast<size_t>(
      dl.getTypeStoreSize(const_cast<llvm::Type*>(ty)).getFixedValue());
  if (sz == 1) {
    *reinterpret_cast<volatile uint8_t*>(addr) = raw[0];
    return;
  }
  if (sz == 2) {
    uint16_t v = 0;
    std::memcpy(&v, raw.data(), 2);
    *reinterpret_cast<volatile uint16_t*>(addr) = v;
    return;
  }
  if (sz == 4) {
    uint32_t v = 0;
    std::memcpy(&v, raw.data(), 4);
    *reinterpret_cast<volatile uint32_t*>(addr) = v;
    return;
  }
  if (sz == 8) {
    uint64_t v = 0;
    std::memcpy(&v, raw.data(), 8);
    *reinterpret_cast<volatile uint64_t*>(addr) = v;
    return;
  }
  auto* p = reinterpret_cast<volatile uint8_t*>(addr);
  for (size_t i = 0; i < sz; ++i) p[i] = raw[i];
}

InterpValue atomicLoadMem(const llvm::Type* ty,
                          const void* addr,
                          llvm::AtomicOrdering ord,
                          const llvm::DataLayout& dl) {
  const size_t sz = static_cast<size_t>(
      dl.getTypeStoreSize(const_cast<llvm::Type*>(ty)).getFixedValue());
  const int mo = toGccLoadOrder(ord);
  if (sz == 1) {
    uint8_t v = __atomic_load_n(reinterpret_cast<const uint8_t*>(addr), mo);
    return rawBytesToValue(ty, &v, 1, dl);
  }
  if (sz == 2) {
    uint16_t v = __atomic_load_n(reinterpret_cast<const uint16_t*>(addr), mo);
    return rawBytesToValue(ty, reinterpret_cast<const uint8_t*>(&v), 2, dl);
  }
  if (sz == 4) {
    uint32_t v = __atomic_load_n(reinterpret_cast<const uint32_t*>(addr), mo);
    return rawBytesToValue(ty, reinterpret_cast<const uint8_t*>(&v), 4, dl);
  }
  if (sz == 8) {
    uint64_t v = __atomic_load_n(reinterpret_cast<const uint64_t*>(addr), mo);
    return rawBytesToValue(ty, reinterpret_cast<const uint8_t*>(&v), 8, dl);
  }
  std::lock_guard<std::mutex> lock(atomic128LockFor(addr));
  return loadValueFromMemory(ty, addr, dl);
}

void atomicStoreMem(const InterpValue& val,
                    const llvm::Type* ty,
                    void* addr,
                    llvm::AtomicOrdering ord,
                    const llvm::DataLayout& dl) {
  std::vector<uint8_t> raw = valueToRawBytes(val, ty, dl);
  const size_t sz = static_cast<size_t>(
      dl.getTypeStoreSize(const_cast<llvm::Type*>(ty)).getFixedValue());
  const int mo = toGccStoreOrder(ord);
  if (sz == 1) {
    __atomic_store_n(reinterpret_cast<uint8_t*>(addr), raw[0], mo);
    return;
  }
  if (sz == 2) {
    uint16_t v = 0;
    std::memcpy(&v, raw.data(), 2);
    __atomic_store_n(reinterpret_cast<uint16_t*>(addr), v, mo);
    return;
  }
  if (sz == 4) {
    uint32_t v = 0;
    std::memcpy(&v, raw.data(), 4);
    __atomic_store_n(reinterpret_cast<uint32_t*>(addr), v, mo);
    return;
  }
  if (sz == 8) {
    uint64_t v = 0;
    std::memcpy(&v, raw.data(), 8);
    __atomic_store_n(reinterpret_cast<uint64_t*>(addr), v, mo);
    return;
  }
  std::lock_guard<std::mutex> lock(atomic128LockFor(addr));
  storeValueToMemory(val, ty, addr, dl);
}

template <typename T>
bool atomicCasTyped(void* addr,
                    T& expected,
                    T desired,
                    bool weak,
                    int succ_ord,
                    int fail_ord) {
  return __atomic_compare_exchange_n(
      reinterpret_cast<T*>(addr), &expected, desired, weak, succ_ord, fail_ord);
}

InterpValue computeAtomicRMWValue(llvm::AtomicRMWInst::BinOp op,
                                  const InterpValue& old_val,
                                  const InterpValue& arg_val,
                                  const llvm::Type* ty,
                                  const llvm::DataLayout& dl) {
  if (op == llvm::AtomicRMWInst::Xchg) return arg_val;

  if (ty->isFloatingPointTy()) {
    llvm::APFloat a = old_val.toAPFloat(ty);
    llvm::APFloat b = arg_val.toAPFloat(ty);
    switch (op) {
      case llvm::AtomicRMWInst::FAdd:
        a.add(b, llvm::APFloat::rmNearestTiesToEven);
        return InterpValue::makeAPFloat(a, ty);
      case llvm::AtomicRMWInst::FSub:
        a.subtract(b, llvm::APFloat::rmNearestTiesToEven);
        return InterpValue::makeAPFloat(a, ty);
      case llvm::AtomicRMWInst::FMax:
        return InterpValue::makeAPFloat(llvm::maxnum(a, b), ty);
      case llvm::AtomicRMWInst::FMin:
        return InterpValue::makeAPFloat(llvm::minnum(a, b), ty);
      case llvm::AtomicRMWInst::FMaximum:
        return InterpValue::makeAPFloat(llvm::maximum(a, b), ty);
      case llvm::AtomicRMWInst::FMinimum:
        return InterpValue::makeAPFloat(llvm::minimum(a, b), ty);
      default:
        return arg_val;
    }
  }

  const unsigned bits =
      ty->isPointerTy() ? 64u : static_cast<unsigned>(dl.getTypeSizeInBits(const_cast<llvm::Type*>(ty)).getFixedValue());
  llvm::APInt a = old_val.toAPInt(bits);
  llvm::APInt b = arg_val.toAPInt(bits);
  llvm::APInt res = b;
  switch (op) {
    case llvm::AtomicRMWInst::Add: res = a + b; break;
    case llvm::AtomicRMWInst::Sub: res = a - b; break;
    case llvm::AtomicRMWInst::And: res = a & b; break;
    case llvm::AtomicRMWInst::Nand: res = ~(a & b); break;
    case llvm::AtomicRMWInst::Or:  res = a | b; break;
    case llvm::AtomicRMWInst::Xor: res = a ^ b; break;
    case llvm::AtomicRMWInst::Max: res = a.sgt(b) ? a : b; break;
    case llvm::AtomicRMWInst::Min: res = a.slt(b) ? a : b; break;
    case llvm::AtomicRMWInst::UMax: res = a.ugt(b) ? a : b; break;
    case llvm::AtomicRMWInst::UMin: res = a.ult(b) ? a : b; break;
    case llvm::AtomicRMWInst::UIncWrap:
      res = a.uge(b) ? llvm::APInt(bits, 0) : (a + 1);
      break;
    case llvm::AtomicRMWInst::UDecWrap:
      res = (a.isZero() || a.ugt(b)) ? b : (a - 1);
      break;
    case llvm::AtomicRMWInst::USubCond:
      res = a.uge(b) ? (a - b) : a;
      break;
    case llvm::AtomicRMWInst::USubSat:
      res = a.usub_sat(b);
      break;
    default:
      break;
  }
  if (ty->isPointerTy()) {
    return InterpValue::makePointer(reinterpret_cast<void*>(static_cast<uintptr_t>(res.getZExtValue())));
  }
  return InterpValue::makeAPInt(res);
}

// Helper for scalar FP intrinsics (supports float, double, and APFloat fallback via double).
double evalUnaryMathDouble(llvm::Intrinsic::ID id, double x) {
  switch (id) {
    case llvm::Intrinsic::sqrt: return std::sqrt(x);
    case llvm::Intrinsic::sin: return std::sin(x);
    case llvm::Intrinsic::cos: return std::cos(x);
    case llvm::Intrinsic::fabs: return std::fabs(x);
    case llvm::Intrinsic::floor: return std::floor(x);
    case llvm::Intrinsic::ceil: return std::ceil(x);
    case llvm::Intrinsic::round: return std::round(x);
    case llvm::Intrinsic::roundeven: return std::nearbyint(x);
    case llvm::Intrinsic::trunc: return std::trunc(x);
    case llvm::Intrinsic::rint: return std::rint(x);
    case llvm::Intrinsic::nearbyint: return std::nearbyint(x);
    case llvm::Intrinsic::exp: return std::exp(x);
    case llvm::Intrinsic::exp2: return std::exp2(x);
    case llvm::Intrinsic::log: return std::log(x);
    case llvm::Intrinsic::log2: return std::log2(x);
    case llvm::Intrinsic::log10: return std::log10(x);
    default: return x;
  }
}

InterpValue makeFPFromDouble(double d, const llvm::Type* ty) {
  if (ty->isFloatTy()) return InterpValue::makeFloat(static_cast<float>(d));
  if (ty->isDoubleTy()) return InterpValue::makeDouble(d);
  llvm::APFloat ap(d);
  bool loses = false;
  ap.convert(ty->getFltSemantics(), llvm::APFloat::rmNearestTiesToEven, &loses);
  return InterpValue::makeAPFloat(ap, ty);
}

double extractAsDouble(const InterpValue& v, const llvm::Type* ty) {
  if (ty->isFloatTy()) return static_cast<double>(v.f32);
  if (ty->isDoubleTy()) return v.f64;
  llvm::APFloat ap = v.toAPFloat(ty);
  bool loses = false;
  ap.convert(llvm::APFloat::IEEEdouble(), llvm::APFloat::rmNearestTiesToEven, &loses);
  return ap.convertToDouble();
}

}  // namespace

struct IRInterpreter::Impl {
  VMConfig cfg;
  hotswap::TrampolineTable* trampolines = nullptr;
  hotswap::MetadataStore* metadata = nullptr;
  hotswap::EpochReclaimer* reclaimer = nullptr;

  FFIBridge ffi;

  mutable std::shared_mutex mu;
  SymbolAddressResolver symbol_resolver;
  TierUpCallback tier_up_cb;
  InlineAsmFallbackCallback inline_asm_fallback_cb;

  // Trace configuration (protected by `mu`)
  bool has_trace_regex = false;
  std::regex trace_regex;

  std::atomic<uint64_t> next_handle{1};
  std::atomic<uint64_t> next_tls_id{1};
  std::atomic<uint64_t> total_instructions{0};
  std::atomic<uint64_t> total_calls{0};

  // Registered modules and symbol maps (protected by `mu`)
  std::unordered_map<hotswap::GenerationResourceHandle, std::shared_ptr<LoadedModule>>
      modules_by_handle;
  std::unordered_map<std::string, std::shared_ptr<FunctionEntry>> functions_by_name;
  std::unordered_map<void*, std::shared_ptr<FunctionEntry>> closure_to_entry;
  std::unordered_map<void*, SlotId> stub_to_slot;
  std::unordered_map<std::string, void*> global_symbol_addrs;
  std::unordered_map<const llvm::GlobalIFunc*, void*> ifunc_cache;

  Impl(const VMConfig& c,
       hotswap::TrampolineTable* t,
       hotswap::MetadataStore* m,
       hotswap::EpochReclaimer* r)
      : cfg(c), trampolines(t), metadata(m), reclaimer(r) {
    if (!cfg.trace_ir_regex.empty()) {
      setTraceRegex(cfg.trace_ir_regex);
    }
  }

  void setTraceRegex(const std::string& pattern) {
    std::unique_lock<std::shared_mutex> lock(mu);
    if (pattern.empty()) {
      has_trace_regex = false;
    } else {
      trace_regex = std::regex(pattern);
      has_trace_regex = true;
    }
  }

  bool shouldTraceFunction(std::string_view name) const {
    std::shared_lock<std::shared_mutex> lock(mu);
    if (!has_trace_regex) return false;
    return std::regex_search(name.begin(), name.end(), trace_regex);
  }

  void* resolveExternalSymbol(std::string_view name) const {
    SymbolAddressResolver res_cb;
    {
      std::shared_lock<std::shared_mutex> lock(mu);
      if (auto it = global_symbol_addrs.find(std::string(name)); it != global_symbol_addrs.end()) {
        return it->second;
      }
      if (auto fit = functions_by_name.find(std::string(name)); fit != functions_by_name.end()) {
        if (trampolines) {
          if (auto slot = trampolines->lookupSlot(fit->second->canonical_name)) {
            return trampolines->getStubAddr(*slot);
          }
        }
        return fit->second->closure_ptr;
      }
      res_cb = symbol_resolver;
    }
    if (res_cb) {
      if (void* p = res_cb(name)) return p;
    }
    // Fallback to process RTLD_DEFAULT only when no custom symbol resolver is installed
    // (preserves strict guest-first library isolation when integrated inside LLVMVM).
    if (!res_cb) {
      std::string zname(name);
      return dlsym(RTLD_DEFAULT, zname.c_str());
    }
    return nullptr;
  }

  // Returns canonical callable pointer for an llvm::Function* (StubAddr if in TrampolineTable,
  // else Tier 0 closure, else externally resolved symbol).
  void* getFunctionPointer(const llvm::Function* F, const LoadedModule* mod) {
    if (!F) return nullptr;
    if (mod) {
      auto it = mod->local_funcs.find(F);
      if (it != mod->local_funcs.end()) {
        const auto& entry = it->second;
        if (trampolines) {
          if (auto slot = trampolines->lookupSlot(entry->canonical_name)) {
            void* stub = trampolines->getStubAddr(*slot);
            std::unique_lock<std::shared_mutex> lock(mu);
            stub_to_slot[stub] = *slot;
            return stub;
          }
        }
        if (entry->closure_ptr) return entry->closure_ptr;
      }
    }
    std::string canon = stripVersionSuffix(F->getName());
    if (trampolines) {
      if (auto slot = trampolines->lookupSlot(canon)) {
        void* stub = trampolines->getStubAddr(*slot);
        std::unique_lock<std::shared_mutex> lock(mu);
        stub_to_slot[stub] = *slot;
        return stub;
      }
    }
    return resolveExternalSymbol(canon);
  }

  // Returns native host address for an llvm::GlobalVariable*.
  void* getGlobalPointer(const llvm::GlobalVariable* GV, const LoadedModule* mod) {
    if (!GV) return nullptr;
    if (mod) {
      if (auto it = mod->global_addrs.find(GV); it != mod->global_addrs.end()) {
        return it->second;
      }
      if (auto tit = mod->tls_vars.find(GV); tit != mod->tls_vars.end()) {
        return getThreadLocalAddr(tit->second);
      }
    }
    return resolveExternalSymbol(GV->getName());
  }

  // Evaluates any LLVM Constant (including ConstantExpr, ConstantAggregate, Globals, BlockAddress).
  Result<InterpValue> evalConstant(const llvm::Constant* C,
                                   const LoadedModule* mod,
                                   const llvm::DataLayout& dl) {
    if (!C) return InterpValue::makeVoid();
    llvm::Type* ty = C->getType();

    if (const auto* CI = llvm::dyn_cast<llvm::ConstantInt>(C)) {
      return InterpValue::makeAPInt(CI->getValue());
    }
    if (const auto* CFP = llvm::dyn_cast<llvm::ConstantFP>(C)) {
      return InterpValue::makeAPFloat(CFP->getValueAPF(), ty);
    }
    if (llvm::isa<llvm::ConstantPointerNull>(C)) {
      return InterpValue::makePointer(nullptr);
    }
    if (llvm::isa<llvm::UndefValue>(C) || llvm::isa<llvm::PoisonValue>(C) ||
        llvm::isa<llvm::ConstantAggregateZero>(C)) {
      return InterpValue::makeZero(ty, dl);
    }
    if (const auto* GV = llvm::dyn_cast<llvm::GlobalVariable>(C)) {
      return InterpValue::makePointer(getGlobalPointer(GV, mod));
    }
    if (const auto* F = llvm::dyn_cast<llvm::Function>(C)) {
      return InterpValue::makePointer(getFunctionPointer(F, mod));
    }
    if (const auto* GA = llvm::dyn_cast<llvm::GlobalAlias>(C)) {
      return evalConstant(GA->getAliasee(), mod, dl);
    }
    if (const auto* GI = llvm::dyn_cast<llvm::GlobalIFunc>(C)) {
      {
        std::shared_lock<std::shared_mutex> lock(mu);
        if (auto it = ifunc_cache.find(GI); it != ifunc_cache.end()) {
          return InterpValue::makePointer(it->second);
        }
      }
      if (void* ext = resolveExternalSymbol(GI->getName())) {
        return InterpValue::makePointer(ext);
      }
      if (const auto* resolver_fn = llvm::dyn_cast<llvm::Function>(GI->getResolverFunction())) {
        void* resolver_ptr = getFunctionPointer(resolver_fn, mod);
        if (resolver_ptr) {
          auto res = ffi.callNative(resolver_ptr, resolver_fn, dl, {});
          if (res.ok()) {
            void* resolved = res.value().ptr;
            std::unique_lock<std::shared_mutex> lock(mu);
            ifunc_cache[GI] = resolved;
            return InterpValue::makePointer(resolved);
          }
        }
      }
      return InterpValue::makePointer(nullptr);
    }
    if (const auto* BA = llvm::dyn_cast<llvm::BlockAddress>(C)) {
      return InterpValue::makePointer(const_cast<llvm::BasicBlock*>(BA->getBasicBlock()));
    }
    if (const auto* DSO = llvm::dyn_cast<llvm::DSOLocalEquivalent>(C)) {
      return evalConstant(DSO->getGlobalValue(), mod, dl);
    }
    if (const auto* NC = llvm::dyn_cast<llvm::NoCFIValue>(C)) {
      return evalConstant(NC->getGlobalValue(), mod, dl);
    }
    if (const auto* CDS = llvm::dyn_cast<llvm::ConstantDataSequential>(C)) {
      if (const auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(ty)) {
        InterpValue vec = InterpValue::makeZero(vt, dl);
        for (unsigned i = 0; i < CDS->getNumElements(); ++i) {
          auto ev = evalConstant(CDS->getElementAsConstant(i), mod, dl);
          if (!ev.ok()) return ev.error();
          vec = insertVectorElement(vec, ev.value(), vt, i, dl);
        }
        return vec;
      }
      // ConstantDataArray: raw little-endian bytes match DataLayout directly for standard types
      llvm::StringRef raw = CDS->getRawDataValues();
      const size_t alloc_sz = static_cast<size_t>(dl.getTypeAllocSize(ty).getFixedValue());
      std::vector<uint8_t> buf(alloc_sz, 0);
      if (raw.size() == alloc_sz) {
        std::memcpy(buf.data(), raw.data(), alloc_sz);
      } else {
        auto* at = llvm::cast<llvm::ArrayType>(ty);
        llvm::Type* et = at->getElementType();
        size_t stride = static_cast<size_t>(dl.getTypeAllocSize(et).getFixedValue());
        for (unsigned i = 0; i < CDS->getNumElements(); ++i) {
          auto ev = evalConstant(CDS->getElementAsConstant(i), mod, dl);
          if (!ev.ok()) return ev.error();
          storeValueToMemory(ev.value(), et, buf.data() + i * stride, dl);
        }
      }
      return InterpValue::makeAggregate(std::move(buf));
    }
    if (const auto* CS = llvm::dyn_cast<llvm::ConstantStruct>(C)) {
      auto* st = CS->getType();
      const llvm::StructLayout* sl = dl.getStructLayout(st);
      std::vector<uint8_t> buf(static_cast<size_t>(sl->getSizeInBytes()), 0);
      for (unsigned i = 0; i < CS->getNumOperands(); ++i) {
        auto ev = evalConstant(CS->getOperand(i), mod, dl);
        if (!ev.ok()) return ev.error();
        size_t off = static_cast<size_t>(sl->getElementOffset(i));
        storeValueToMemory(ev.value(), st->getElementType(i), buf.data() + off, dl);
      }
      return InterpValue::makeAggregate(std::move(buf));
    }
    if (const auto* CA = llvm::dyn_cast<llvm::ConstantArray>(C)) {
      auto* at = CA->getType();
      llvm::Type* et = at->getElementType();
      const size_t stride = static_cast<size_t>(dl.getTypeAllocSize(et).getFixedValue());
      const size_t total = static_cast<size_t>(dl.getTypeAllocSize(at).getFixedValue());
      std::vector<uint8_t> buf(total, 0);
      for (unsigned i = 0; i < CA->getNumOperands(); ++i) {
        auto ev = evalConstant(CA->getOperand(i), mod, dl);
        if (!ev.ok()) return ev.error();
        storeValueToMemory(ev.value(), et, buf.data() + i * stride, dl);
      }
      return InterpValue::makeAggregate(std::move(buf));
    }
    if (const auto* CV = llvm::dyn_cast<llvm::ConstantVector>(C)) {
      auto* vt = llvm::cast<llvm::FixedVectorType>(ty);
      InterpValue vec = InterpValue::makeZero(vt, dl);
      for (unsigned i = 0; i < CV->getNumOperands(); ++i) {
        auto ev = evalConstant(CV->getOperand(i), mod, dl);
        if (!ev.ok()) return ev.error();
        vec = insertVectorElement(vec, ev.value(), vt, i, dl);
      }
      return vec;
    }
    if (const auto* CE = llvm::dyn_cast<llvm::ConstantExpr>(C)) {
      return evalConstantExpr(CE, mod, dl);
    }

    return Error::make(ErrorCode::Unsupported, "Unsupported LLVM Constant kind");
  }

  Result<InterpValue> evalConstantExpr(const llvm::ConstantExpr* CE,
                                       const LoadedModule* mod,
                                       const llvm::DataLayout& dl) {
    const unsigned opc = CE->getOpcode();
    if (opc == llvm::Instruction::GetElementPtr) {
      const auto* gep_op = llvm::cast<llvm::GEPOperator>(CE);
      auto base_res = evalConstant(CE->getOperand(0), mod, dl);
      if (!base_res.ok()) return base_res.error();
      llvm::Type* src_ty = gep_op->getSourceElementType();

      if (const auto* rvt = llvm::dyn_cast<llvm::FixedVectorType>(CE->getType())) {
        const uint64_t n = rvt->getNumElements();
        InterpValue out = InterpValue::makeZero(rvt, dl);
        std::vector<InterpValue> idx_vals;
        idx_vals.reserve(CE->getNumOperands() - 1);
        for (unsigned i = 1; i < CE->getNumOperands(); ++i) {
          auto ir = evalConstant(CE->getOperand(i), mod, dl);
          if (!ir.ok()) return ir.error();
          idx_vals.push_back(std::move(ir.value()));
        }
        for (uint64_t lane = 0; lane < n; ++lane) {
          void* bp = nullptr;
          if (const auto* bvt = llvm::dyn_cast<llvm::FixedVectorType>(CE->getOperand(0)->getType())) {
            bp = extractVectorElement(base_res.value(), bvt, lane, dl).ptr;
          } else {
            bp = base_res.value().ptr;
          }
          std::vector<int64_t> lane_idxs;
          lane_idxs.reserve(idx_vals.size());
          for (unsigned i = 1; i < CE->getNumOperands(); ++i) {
            if (const auto* ivt = llvm::dyn_cast<llvm::FixedVectorType>(CE->getOperand(i)->getType())) {
              lane_idxs.push_back(extractVectorElement(idx_vals[i - 1], ivt, lane, dl).asS64());
            } else {
              lane_idxs.push_back(idx_vals[i - 1].asS64());
            }
          }
          void* res_p = computeScalarGEP(bp, src_ty, lane_idxs, dl);
          out = insertVectorElement(out, InterpValue::makePointer(res_p), rvt, lane, dl);
        }
        return out;
      }

      std::vector<int64_t> indices;
      indices.reserve(CE->getNumOperands() - 1);
      for (unsigned i = 1; i < CE->getNumOperands(); ++i) {
        auto ir = evalConstant(CE->getOperand(i), mod, dl);
        if (!ir.ok()) return ir.error();
        indices.push_back(ir.value().asS64());
      }
      return InterpValue::makePointer(
          computeScalarGEP(base_res.value().ptr, src_ty, indices, dl));
    }

    if (CE->isCast()) {
      auto op0 = evalConstant(CE->getOperand(0), mod, dl);
      if (!op0.ok()) return op0.error();
      return evalCastOp(opc, op0.value(), CE->getOperand(0)->getType(), CE->getType(), dl);
    }

    if (opc == llvm::Instruction::FNeg) {
      auto op0 = evalConstant(CE->getOperand(0), mod, dl);
      if (!op0.ok()) return op0.error();
      llvm::Type* ty = CE->getType();
      if (const auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(ty)) {
        InterpValue out = InterpValue::makeZero(vt, dl);
        llvm::Type* et = vt->getElementType();
        for (uint64_t i = 0; i < vt->getNumElements(); ++i) {
          llvm::APFloat ap = extractVectorElement(op0.value(), vt, i, dl).toAPFloat(et);
          ap.changeSign();
          out = insertVectorElement(out, InterpValue::makeAPFloat(ap, et), vt, i, dl);
        }
        return out;
      }
      if (ty->isFloatTy()) return InterpValue::makeFloat(-op0.value().f32);
      if (ty->isDoubleTy()) return InterpValue::makeDouble(-op0.value().f64);
      llvm::APFloat ap = op0.value().toAPFloat(ty);
      ap.changeSign();
      return InterpValue::makeAPFloat(ap, ty);
    }

    if (opc >= llvm::Instruction::BinaryOpsBegin && opc < llvm::Instruction::BinaryOpsEnd) {
      auto op0 = evalConstant(CE->getOperand(0), mod, dl);
      auto op1 = evalConstant(CE->getOperand(1), mod, dl);
      if (!op0.ok()) return op0.error();
      if (!op1.ok()) return op1.error();
      return evalBinaryOp(opc, op0.value(), op1.value(), CE->getType(), dl);
    }

    if (opc == llvm::Instruction::ExtractElement) {
      auto v = evalConstant(CE->getOperand(0), mod, dl);
      auto idx = evalConstant(CE->getOperand(1), mod, dl);
      if (!v.ok()) return v.error();
      if (!idx.ok()) return idx.error();
      return extractVectorElement(
          v.value(), llvm::cast<llvm::FixedVectorType>(CE->getOperand(0)->getType()),
          idx.value().asU64(), dl);
    }
    if (opc == llvm::Instruction::InsertElement) {
      auto v = evalConstant(CE->getOperand(0), mod, dl);
      auto e = evalConstant(CE->getOperand(1), mod, dl);
      auto idx = evalConstant(CE->getOperand(2), mod, dl);
      if (!v.ok()) return v.error();
      if (!e.ok()) return e.error();
      if (!idx.ok()) return idx.error();
      return insertVectorElement(
          v.value(), e.value(), llvm::cast<llvm::FixedVectorType>(CE->getType()),
          idx.value().asU64(), dl);
    }
    if (opc == llvm::Instruction::ShuffleVector) {
      auto v1 = evalConstant(CE->getOperand(0), mod, dl);
      auto v2 = evalConstant(CE->getOperand(1), mod, dl);
      if (!v1.ok()) return v1.error();
      if (!v2.ok()) return v2.error();
      auto* in_vt = llvm::cast<llvm::FixedVectorType>(CE->getOperand(0)->getType());
      auto* out_vt = llvm::cast<llvm::FixedVectorType>(CE->getType());
      llvm::SmallVector<int, 16> mask;
      llvm::ShuffleVectorInst::getShuffleMask(CE->getOperand(2), mask);
      const uint64_t n1 = in_vt->getNumElements();
      InterpValue out = InterpValue::makeZero(out_vt, dl);
      for (size_t i = 0; i < mask.size(); ++i) {
        int m = mask[i];
        InterpValue elem = (m < 0)
                               ? InterpValue::makeZero(out_vt->getElementType(), dl)
                               : (static_cast<uint64_t>(m) < n1
                                      ? extractVectorElement(v1.value(), in_vt, m, dl)
                                      : extractVectorElement(v2.value(), in_vt, m - n1, dl));
        out = insertVectorElement(out, elem, out_vt, i, dl);
      }
      return out;
    }

    return Error::make(ErrorCode::Unsupported,
                       std::string("Unsupported ConstantExpr opcode: ") + CE->getOpcodeName());
  }

  Result<InterpValue> evalValue(const llvm::Value* V, ExecFrame& frame) {
    if (auto it = frame.values.find(V); it != frame.values.end()) {
      return it->second;
    }
    if (const auto* C = llvm::dyn_cast<llvm::Constant>(V)) {
      return evalConstant(C, frame.mod.get(), *frame.dl);
    }
    if (llvm::isa<llvm::MetadataAsValue>(V)) {
      return InterpValue::makeVoid();
    }
    return Error::make(ErrorCode::InterpError, "Undefined SSA value referenced during execution");
  }

  // Dispatches an LLVM intrinsic call. Returns `std::nullopt` if not handled (caller falls back).
  std::optional<Result<InterpValue>> tryExecuteIntrinsic(
      llvm::Intrinsic::ID id,
      const llvm::CallBase& CB,
      const std::vector<InterpValue>& args,
      ExecFrame& frame) {
    const llvm::DataLayout& dl = *frame.dl;
    llvm::Type* ret_ty = CB.getType();

    // Helper to apply an element-wise integer/FP operation across scalar or FixedVectorType.
    auto mapElementwise = [&](llvm::Type* ty, auto&& scalar_fn) -> InterpValue {
      if (const auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(ty)) {
        InterpValue out = InterpValue::makeZero(vt, dl);
        llvm::Type* et = vt->getElementType();
        for (uint64_t i = 0; i < vt->getNumElements(); ++i) {
          out = insertVectorElement(out, scalar_fn(i, et, vt), vt, i, dl);
        }
        return out;
      }
      return scalar_fn(0, ty, nullptr);
    };

    switch (id) {
      // No-op / debug / lifetime / optimizer hint intrinsics
      case llvm::Intrinsic::assume:
      case llvm::Intrinsic::lifetime_start:
      case llvm::Intrinsic::lifetime_end:
      case llvm::Intrinsic::invariant_end:
      case llvm::Intrinsic::dbg_declare:
      case llvm::Intrinsic::dbg_value:
      case llvm::Intrinsic::dbg_assign:
      case llvm::Intrinsic::dbg_label:
      case llvm::Intrinsic::donothing:
      case llvm::Intrinsic::prefetch:
      case llvm::Intrinsic::experimental_noalias_scope_decl:
      case llvm::Intrinsic::var_annotation:
      case llvm::Intrinsic::vaend:
        return Result<InterpValue>(InterpValue::makeVoid());

      case llvm::Intrinsic::invariant_start:
        return Result<InterpValue>(InterpValue::makePointer(nullptr));

      case llvm::Intrinsic::expect:
      case llvm::Intrinsic::expect_with_probability:
      case llvm::Intrinsic::launder_invariant_group:
      case llvm::Intrinsic::strip_invariant_group:
      case llvm::Intrinsic::threadlocal_address:
      case llvm::Intrinsic::annotation:
      case llvm::Intrinsic::ptr_annotation:
        return Result<InterpValue>(args.empty() ? InterpValue::makeVoid() : args[0]);

      case llvm::Intrinsic::is_constant:
        return Result<InterpValue>(InterpValue::makeInt(0, 1));

      case llvm::Intrinsic::objectsize: {
        // arg 1 is `min` flag: if true return 0, else return all-ones (-1).
        bool min_flag = args.size() >= 2 ? args[1].asBool() : false;
        unsigned bits = ret_ty->getIntegerBitWidth();
        return Result<InterpValue>(
            min_flag ? InterpValue::makeInt(0, bits)
                     : InterpValue::makeAPInt(llvm::APInt::getAllOnes(bits)));
      }

      case llvm::Intrinsic::type_test:
      case llvm::Intrinsic::public_type_test:
        return Result<InterpValue>(InterpValue::makeInt(1, 1));

      case llvm::Intrinsic::type_checked_load:
      case llvm::Intrinsic::type_checked_load_relative: {
        // Returns { ptr, i1 }
        auto* base = static_cast<const uint8_t*>(args[0].ptr);
        uint64_t off = args[1].asU64();
        void* loaded = nullptr;
        if (id == llvm::Intrinsic::type_checked_load) {
          std::memcpy(&loaded, base + off, sizeof(void*));
        } else {
          int32_t rel = 0;
          std::memcpy(&rel, base + off, sizeof(int32_t));
          loaded = const_cast<uint8_t*>(base + off + rel);
        }
        InterpValue agg = InterpValue::makeZero(ret_ty, dl);
        agg = insertAggregateValue(agg, InterpValue::makePointer(loaded), ret_ty, {0}, dl);
        agg = insertAggregateValue(agg, InterpValue::makeInt(1, 1), ret_ty, {1}, dl);
        return Result<InterpValue>(std::move(agg));
      }

      // Memory intrinsics
      case llvm::Intrinsic::memcpy:
      case llvm::Intrinsic::memcpy_inline: {
        size_t len = static_cast<size_t>(args[2].asU64());
        if (len > 0 && args[0].ptr && args[1].ptr) {
          std::memcpy(args[0].ptr, args[1].ptr, len);
        }
        return Result<InterpValue>(InterpValue::makeVoid());
      }
      case llvm::Intrinsic::memmove: {
        size_t len = static_cast<size_t>(args[2].asU64());
        if (len > 0 && args[0].ptr && args[1].ptr) {
          std::memmove(args[0].ptr, args[1].ptr, len);
        }
        return Result<InterpValue>(InterpValue::makeVoid());
      }
      case llvm::Intrinsic::memset:
      case llvm::Intrinsic::memset_inline: {
        size_t len = static_cast<size_t>(args[2].asU64());
        int val = static_cast<int>(args[1].asU64() & 0xFFu);
        if (len > 0 && args[0].ptr) {
          std::memset(args[0].ptr, val, len);
        }
        return Result<InterpValue>(InterpValue::makeVoid());
      }

      // Varargs intrinsics (x86_64 SysV ABI)
      case llvm::Intrinsic::vastart: {
        if (!args[0].ptr) {
          return Result<InterpValue>(
              Error::make(ErrorCode::InterpError, "llvm.va_start called with null pointer"));
        }
        SysVVaList ap{};
        ap.gp_offset = 48u;
        ap.fp_offset = 176u;
        ap.overflow_arg_area = frame.va_overflow_buf ? frame.va_overflow_buf.get() : nullptr;
        ap.reg_save_area = frame.va_reg_save_buf ? frame.va_reg_save_buf.get() : nullptr;
        std::memcpy(args[0].ptr, &ap, sizeof(ap));
        return Result<InterpValue>(InterpValue::makeVoid());
      }
      case llvm::Intrinsic::vacopy: {
        if (args[0].ptr && args[1].ptr) {
          std::memcpy(args[0].ptr, args[1].ptr, sizeof(SysVVaList));
        }
        return Result<InterpValue>(InterpValue::makeVoid());
      }

      // Stack save/restore
      case llvm::Intrinsic::stacksave: {
        // Encode stack depth + 1 so cookie is always non-null.
        uintptr_t cookie = frame.allocas.size() + 1;
        return Result<InterpValue>(InterpValue::makePointer(reinterpret_cast<void*>(cookie)));
      }
      case llvm::Intrinsic::stackrestore: {
        uintptr_t cookie = reinterpret_cast<uintptr_t>(args[0].ptr);
        if (cookie > 0 && (cookie - 1) <= frame.allocas.size()) {
          frame.allocas.resize(cookie - 1);
        }
        return Result<InterpValue>(InterpValue::makeVoid());
      }
      case llvm::Intrinsic::frameaddress:
      case llvm::Intrinsic::returnaddress:
        return Result<InterpValue>(InterpValue::makePointer(nullptr));

      case llvm::Intrinsic::eh_typeid_for: {
        uintptr_t p = reinterpret_cast<uintptr_t>(args[0].ptr);
        uint32_t tid = static_cast<uint32_t>((p >> 3) ^ (p >> 19));
        if (tid == 0) tid = 1;
        return Result<InterpValue>(InterpValue::makeInt(tid, 32));
      }

      case llvm::Intrinsic::trap:
      case llvm::Intrinsic::debugtrap:
        return Result<InterpValue>(
            Error::make(ErrorCode::InterpError, "Executed llvm.trap / llvm.debugtrap"));

      // Overflow arithmetic intrinsics: returns { T result, i1 overflow }
      case llvm::Intrinsic::sadd_with_overflow:
      case llvm::Intrinsic::uadd_with_overflow:
      case llvm::Intrinsic::ssub_with_overflow:
      case llvm::Intrinsic::usub_with_overflow:
      case llvm::Intrinsic::smul_with_overflow:
      case llvm::Intrinsic::umul_with_overflow: {
        auto* st = llvm::cast<llvm::StructType>(ret_ty);
        llvm::Type* val_ty = st->getElementType(0);
        llvm::Type* ov_ty = st->getElementType(1);
        auto computePair = [&](const llvm::APInt& a, const llvm::APInt& b)
            -> std::pair<llvm::APInt, bool> {
          bool ov = false;
          llvm::APInt r(a.getBitWidth(), 0);
          switch (id) {
            case llvm::Intrinsic::sadd_with_overflow: r = a.sadd_ov(b, ov); break;
            case llvm::Intrinsic::uadd_with_overflow: r = a.uadd_ov(b, ov); break;
            case llvm::Intrinsic::ssub_with_overflow: r = a.ssub_ov(b, ov); break;
            case llvm::Intrinsic::usub_with_overflow: r = a.usub_ov(b, ov); break;
            case llvm::Intrinsic::smul_with_overflow: r = a.smul_ov(b, ov); break;
            case llvm::Intrinsic::umul_with_overflow: r = a.umul_ov(b, ov); break;
            default: break;
          }
          return {r, ov};
        };

        InterpValue res_val, ov_val;
        if (const auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(val_ty)) {
          auto* ov_vt = llvm::cast<llvm::FixedVectorType>(ov_ty);
          unsigned bits = vt->getElementType()->getIntegerBitWidth();
          res_val = InterpValue::makeZero(vt, dl);
          ov_val = InterpValue::makeZero(ov_vt, dl);
          for (uint64_t i = 0; i < vt->getNumElements(); ++i) {
            auto [r, ov] = computePair(
                extractVectorElement(args[0], vt, i, dl).toAPInt(bits),
                extractVectorElement(args[1], vt, i, dl).toAPInt(bits));
            res_val = insertVectorElement(res_val, InterpValue::makeAPInt(r), vt, i, dl);
            ov_val = insertVectorElement(ov_val, InterpValue::makeInt(ov ? 1 : 0, 1), ov_vt, i, dl);
          }
        } else {
          unsigned bits = val_ty->getIntegerBitWidth();
          auto [r, ov] = computePair(args[0].toAPInt(bits), args[1].toAPInt(bits));
          res_val = InterpValue::makeAPInt(r);
          ov_val = InterpValue::makeInt(ov ? 1 : 0, 1);
        }
        InterpValue agg = InterpValue::makeZero(st, dl);
        agg = insertAggregateValue(agg, res_val, st, {0}, dl);
        agg = insertAggregateValue(agg, ov_val, st, {1}, dl);
        return Result<InterpValue>(std::move(agg));
      }

      // Saturating arithmetic
      case llvm::Intrinsic::sadd_sat:
      case llvm::Intrinsic::uadd_sat:
      case llvm::Intrinsic::ssub_sat:
      case llvm::Intrinsic::usub_sat: {
        return Result<InterpValue>(mapElementwise(
            ret_ty, [&](uint64_t i, llvm::Type* et, const llvm::FixedVectorType* vt) {
              unsigned bits = et->getIntegerBitWidth();
              llvm::APInt a = (vt ? extractVectorElement(args[0], vt, i, dl) : args[0]).toAPInt(bits);
              llvm::APInt b = (vt ? extractVectorElement(args[1], vt, i, dl) : args[1]).toAPInt(bits);
              switch (id) {
                case llvm::Intrinsic::sadd_sat: return InterpValue::makeAPInt(a.sadd_sat(b));
                case llvm::Intrinsic::uadd_sat: return InterpValue::makeAPInt(a.uadd_sat(b));
                case llvm::Intrinsic::ssub_sat: return InterpValue::makeAPInt(a.ssub_sat(b));
                case llvm::Intrinsic::usub_sat: return InterpValue::makeAPInt(a.usub_sat(b));
                default: return InterpValue::makeAPInt(a);
              }
            }));
      }

      // Bit manipulation
      case llvm::Intrinsic::ctlz:
      case llvm::Intrinsic::cttz:
      case llvm::Intrinsic::ctpop:
      case llvm::Intrinsic::bswap:
      case llvm::Intrinsic::bitreverse:
      case llvm::Intrinsic::abs: {
        return Result<InterpValue>(mapElementwise(
            ret_ty, [&](uint64_t i, llvm::Type* et, const llvm::FixedVectorType* vt) {
              unsigned bits = et->getIntegerBitWidth();
              llvm::APInt a = (vt ? extractVectorElement(args[0], vt, i, dl) : args[0]).toAPInt(bits);
              switch (id) {
                case llvm::Intrinsic::ctlz:
                  return InterpValue::makeAPInt(llvm::APInt(bits, a.countl_zero()));
                case llvm::Intrinsic::cttz:
                  return InterpValue::makeAPInt(llvm::APInt(bits, a.countr_zero()));
                case llvm::Intrinsic::ctpop:
                  return InterpValue::makeAPInt(llvm::APInt(bits, a.popcount()));
                case llvm::Intrinsic::bswap:
                  return InterpValue::makeAPInt(a.byteSwap());
                case llvm::Intrinsic::bitreverse:
                  return InterpValue::makeAPInt(a.reverseBits());
                case llvm::Intrinsic::abs:
                  return InterpValue::makeAPInt(a.abs());
                default:
                  return InterpValue::makeAPInt(a);
              }
            }));
      }

      case llvm::Intrinsic::fshl:
      case llvm::Intrinsic::fshr: {
        return Result<InterpValue>(mapElementwise(
            ret_ty, [&](uint64_t i, llvm::Type* et, const llvm::FixedVectorType* vt) {
              unsigned bits = et->getIntegerBitWidth();
              llvm::APInt a = (vt ? extractVectorElement(args[0], vt, i, dl) : args[0]).toAPInt(bits);
              llvm::APInt b = (vt ? extractVectorElement(args[1], vt, i, dl) : args[1]).toAPInt(bits);
              llvm::APInt c = (vt ? extractVectorElement(args[2], vt, i, dl) : args[2]).toAPInt(bits);
              llvm::APInt concat = a.concat(b);
              unsigned shift = static_cast<unsigned>(c.urem(bits));
              if (id == llvm::Intrinsic::fshl) {
                return InterpValue::makeAPInt(concat.shl(shift).extractBits(bits, bits));
              }
              return InterpValue::makeAPInt(concat.lshr(shift).extractBits(bits, 0));
            }));
      }

      // Integer min / max / 3-way cmp
      case llvm::Intrinsic::umin:
      case llvm::Intrinsic::umax:
      case llvm::Intrinsic::smin:
      case llvm::Intrinsic::smax: {
        return Result<InterpValue>(mapElementwise(
            ret_ty, [&](uint64_t i, llvm::Type* et, const llvm::FixedVectorType* vt) {
              unsigned bits = et->getIntegerBitWidth();
              llvm::APInt a = (vt ? extractVectorElement(args[0], vt, i, dl) : args[0]).toAPInt(bits);
              llvm::APInt b = (vt ? extractVectorElement(args[1], vt, i, dl) : args[1]).toAPInt(bits);
              switch (id) {
                case llvm::Intrinsic::umin: return InterpValue::makeAPInt(a.ult(b) ? a : b);
                case llvm::Intrinsic::umax: return InterpValue::makeAPInt(a.ugt(b) ? a : b);
                case llvm::Intrinsic::smin: return InterpValue::makeAPInt(a.slt(b) ? a : b);
                case llvm::Intrinsic::smax: return InterpValue::makeAPInt(a.sgt(b) ? a : b);
                default: return InterpValue::makeAPInt(a);
              }
            }));
      }

      case llvm::Intrinsic::scmp:
      case llvm::Intrinsic::ucmp: {
        llvm::Type* op_ty = CB.getArgOperand(0)->getType();
        if (const auto* rvt = llvm::dyn_cast<llvm::FixedVectorType>(ret_ty)) {
          auto* ovt = llvm::cast<llvm::FixedVectorType>(op_ty);
          unsigned op_bits = ovt->getElementType()->getIntegerBitWidth();
          unsigned r_bits = rvt->getElementType()->getIntegerBitWidth();
          InterpValue out = InterpValue::makeZero(rvt, dl);
          for (uint64_t i = 0; i < rvt->getNumElements(); ++i) {
            llvm::APInt a = extractVectorElement(args[0], ovt, i, dl).toAPInt(op_bits);
            llvm::APInt b = extractVectorElement(args[1], ovt, i, dl).toAPInt(op_bits);
            int64_t c = 0;
            if (id == llvm::Intrinsic::scmp) {
              c = a.slt(b) ? -1 : (a.sgt(b) ? 1 : 0);
            } else {
              c = a.ult(b) ? -1 : (a.ugt(b) ? 1 : 0);
            }
            out = insertVectorElement(
                out, InterpValue::makeAPInt(llvm::APInt(r_bits, c, true)), rvt, i, dl);
          }
          return Result<InterpValue>(std::move(out));
        }
        unsigned op_bits = op_ty->getIntegerBitWidth();
        unsigned r_bits = ret_ty->getIntegerBitWidth();
        llvm::APInt a = args[0].toAPInt(op_bits);
        llvm::APInt b = args[1].toAPInt(op_bits);
        int64_t c = (id == llvm::Intrinsic::scmp)
                        ? (a.slt(b) ? -1 : (a.sgt(b) ? 1 : 0))
                        : (a.ult(b) ? -1 : (a.ugt(b) ? 1 : 0));
        return Result<InterpValue>(InterpValue::makeAPInt(llvm::APInt(r_bits, c, true)));
      }

      // Unary FP math
      case llvm::Intrinsic::sqrt:
      case llvm::Intrinsic::sin:
      case llvm::Intrinsic::cos:
      case llvm::Intrinsic::fabs:
      case llvm::Intrinsic::floor:
      case llvm::Intrinsic::ceil:
      case llvm::Intrinsic::round:
      case llvm::Intrinsic::roundeven:
      case llvm::Intrinsic::trunc:
      case llvm::Intrinsic::rint:
      case llvm::Intrinsic::nearbyint:
      case llvm::Intrinsic::exp:
      case llvm::Intrinsic::exp2:
      case llvm::Intrinsic::log:
      case llvm::Intrinsic::log2:
      case llvm::Intrinsic::log10: {
        return Result<InterpValue>(mapElementwise(
            ret_ty, [&](uint64_t i, llvm::Type* et, const llvm::FixedVectorType* vt) {
              InterpValue x = vt ? extractVectorElement(args[0], vt, i, dl) : args[0];
              if (id == llvm::Intrinsic::fabs && !et->isFloatTy() && !et->isDoubleTy()) {
                llvm::APFloat ap = x.toAPFloat(et);
                ap.clearSign();
                return InterpValue::makeAPFloat(ap, et);
              }
              return makeFPFromDouble(evalUnaryMathDouble(id, extractAsDouble(x, et)), et);
            }));
      }

      // Binary/Ternary FP math
      case llvm::Intrinsic::pow:
      case llvm::Intrinsic::copysign:
      case llvm::Intrinsic::minnum:
      case llvm::Intrinsic::maxnum:
      case llvm::Intrinsic::minimum:
      case llvm::Intrinsic::maximum: {
        return Result<InterpValue>(mapElementwise(
            ret_ty, [&](uint64_t i, llvm::Type* et, const llvm::FixedVectorType* vt) {
              InterpValue va = vt ? extractVectorElement(args[0], vt, i, dl) : args[0];
              InterpValue vb = vt ? extractVectorElement(args[1], vt, i, dl) : args[1];
              if (id == llvm::Intrinsic::pow) {
                return makeFPFromDouble(
                    std::pow(extractAsDouble(va, et), extractAsDouble(vb, et)), et);
              }
              if (id == llvm::Intrinsic::copysign) {
                llvm::APFloat a = va.toAPFloat(et);
                llvm::APFloat b = vb.toAPFloat(et);
                a.copySign(b);
                return InterpValue::makeAPFloat(a, et);
              }
              llvm::APFloat a = va.toAPFloat(et);
              llvm::APFloat b = vb.toAPFloat(et);
              switch (id) {
                case llvm::Intrinsic::minnum:  return InterpValue::makeAPFloat(llvm::minnum(a, b), et);
                case llvm::Intrinsic::maxnum:  return InterpValue::makeAPFloat(llvm::maxnum(a, b), et);
                case llvm::Intrinsic::minimum: return InterpValue::makeAPFloat(llvm::minimum(a, b), et);
                case llvm::Intrinsic::maximum: return InterpValue::makeAPFloat(llvm::maximum(a, b), et);
                default: return va;
              }
            }));
      }

      case llvm::Intrinsic::powi: {
        int64_t exp_i = args[1].asS64();
        return Result<InterpValue>(mapElementwise(
            ret_ty, [&](uint64_t i, llvm::Type* et, const llvm::FixedVectorType* vt) {
              InterpValue va = vt ? extractVectorElement(args[0], vt, i, dl) : args[0];
              return makeFPFromDouble(
                  std::pow(extractAsDouble(va, et), static_cast<double>(exp_i)), et);
            }));
      }

      case llvm::Intrinsic::fma:
      case llvm::Intrinsic::fmuladd: {
        return Result<InterpValue>(mapElementwise(
            ret_ty, [&](uint64_t i, llvm::Type* et, const llvm::FixedVectorType* vt) {
              InterpValue va = vt ? extractVectorElement(args[0], vt, i, dl) : args[0];
              InterpValue vb = vt ? extractVectorElement(args[1], vt, i, dl) : args[1];
              InterpValue vc = vt ? extractVectorElement(args[2], vt, i, dl) : args[2];
              if (et->isFloatTy()) {
                return InterpValue::makeFloat(std::fma(va.f32, vb.f32, vc.f32));
              }
              if (et->isDoubleTy()) {
                return InterpValue::makeDouble(std::fma(va.f64, vb.f64, vc.f64));
              }
              llvm::APFloat a = va.toAPFloat(et);
              a.fusedMultiplyAdd(vb.toAPFloat(et), vc.toAPFloat(et),
                                 llvm::APFloat::rmNearestTiesToEven);
              return InterpValue::makeAPFloat(a, et);
            }));
      }

      // Vector horizontal reductions
      case llvm::Intrinsic::vector_reduce_add:
      case llvm::Intrinsic::vector_reduce_mul:
      case llvm::Intrinsic::vector_reduce_and:
      case llvm::Intrinsic::vector_reduce_or:
      case llvm::Intrinsic::vector_reduce_xor:
      case llvm::Intrinsic::vector_reduce_smax:
      case llvm::Intrinsic::vector_reduce_smin:
      case llvm::Intrinsic::vector_reduce_umax:
      case llvm::Intrinsic::vector_reduce_umin: {
        auto* vt = llvm::cast<llvm::FixedVectorType>(CB.getArgOperand(0)->getType());
        unsigned bits = ret_ty->getIntegerBitWidth();
        llvm::APInt acc = extractVectorElement(args[0], vt, 0, dl).toAPInt(bits);
        for (uint64_t i = 1; i < vt->getNumElements(); ++i) {
          llvm::APInt e = extractVectorElement(args[0], vt, i, dl).toAPInt(bits);
          switch (id) {
            case llvm::Intrinsic::vector_reduce_add: acc += e; break;
            case llvm::Intrinsic::vector_reduce_mul: acc *= e; break;
            case llvm::Intrinsic::vector_reduce_and: acc &= e; break;
            case llvm::Intrinsic::vector_reduce_or:  acc |= e; break;
            case llvm::Intrinsic::vector_reduce_xor: acc ^= e; break;
            case llvm::Intrinsic::vector_reduce_smax: if (e.sgt(acc)) acc = e; break;
            case llvm::Intrinsic::vector_reduce_smin: if (e.slt(acc)) acc = e; break;
            case llvm::Intrinsic::vector_reduce_umax: if (e.ugt(acc)) acc = e; break;
            case llvm::Intrinsic::vector_reduce_umin: if (e.ult(acc)) acc = e; break;
            default: break;
          }
        }
        return Result<InterpValue>(InterpValue::makeAPInt(acc));
      }

      case llvm::Intrinsic::vector_reduce_fadd:
      case llvm::Intrinsic::vector_reduce_fmul: {
        // arg 0 is scalar start value, arg 1 is vector
        auto* vt = llvm::cast<llvm::FixedVectorType>(CB.getArgOperand(1)->getType());
        llvm::APFloat acc = args[0].toAPFloat(ret_ty);
        for (uint64_t i = 0; i < vt->getNumElements(); ++i) {
          llvm::APFloat e = extractVectorElement(args[1], vt, i, dl).toAPFloat(ret_ty);
          if (id == llvm::Intrinsic::vector_reduce_fadd) {
            acc.add(e, llvm::APFloat::rmNearestTiesToEven);
          } else {
            acc.multiply(e, llvm::APFloat::rmNearestTiesToEven);
          }
        }
        return Result<InterpValue>(InterpValue::makeAPFloat(acc, ret_ty));
      }

      case llvm::Intrinsic::vector_reduce_fmax:
      case llvm::Intrinsic::vector_reduce_fmin:
      case llvm::Intrinsic::vector_reduce_fmaximum:
      case llvm::Intrinsic::vector_reduce_fminimum: {
        auto* vt = llvm::cast<llvm::FixedVectorType>(CB.getArgOperand(0)->getType());
        llvm::APFloat acc = extractVectorElement(args[0], vt, 0, dl).toAPFloat(ret_ty);
        for (uint64_t i = 1; i < vt->getNumElements(); ++i) {
          llvm::APFloat e = extractVectorElement(args[0], vt, i, dl).toAPFloat(ret_ty);
          switch (id) {
            case llvm::Intrinsic::vector_reduce_fmax: acc = llvm::maxnum(acc, e); break;
            case llvm::Intrinsic::vector_reduce_fmin: acc = llvm::minnum(acc, e); break;
            case llvm::Intrinsic::vector_reduce_fmaximum: acc = llvm::maximum(acc, e); break;
            case llvm::Intrinsic::vector_reduce_fminimum: acc = llvm::minimum(acc, e); break;
            default: break;
          }
        }
        return Result<InterpValue>(InterpValue::makeAPFloat(acc, ret_ty));
      }

      default:
        return std::nullopt;
    }
  }

  // Executes a CallInst or InvokeInst.
  Result<InterpValue> executeCallBase(const llvm::CallBase& CB, ExecFrame& frame) {
    const llvm::DataLayout& dl = *frame.dl;
    llvm::Value* called_op = CB.getCalledOperand();

    // Detect InlineAsm call site.
    if (llvm::isa<llvm::InlineAsm>(called_op)) {
      return Error::make(ErrorCode::Unsupported,
                         "InlineAsm instruction encountered in Tier 0 function '" +
                             frame.fn->getName().str() + "'");
    }

    // Evaluate argument operands.
    const unsigned nargs = CB.arg_size();
    std::vector<InterpValue> args;
    std::vector<const llvm::Type*> arg_types;
    args.reserve(nargs);
    arg_types.reserve(nargs);
    for (unsigned i = 0; i < nargs; ++i) {
      auto av = evalValue(CB.getArgOperand(i), frame);
      if (!av.ok()) return av.error();
      args.push_back(std::move(av.value()));
      arg_types.push_back(CB.getArgOperand(i)->getType());
    }

    // Handle LLVM intrinsics.
    if (const auto* II = llvm::dyn_cast<llvm::IntrinsicInst>(&CB)) {
      if (auto intr_res = tryExecuteIntrinsic(II->getIntrinsicID(), CB, args, frame)) {
        return std::move(*intr_res);
      }
      return Error::make(ErrorCode::Unsupported,
                         "Unsupported LLVM intrinsic: " +
                             CB.getCalledFunction()->getName().str());
    }

    // Helper: execute a Tier 0 FunctionEntry honoring `byval` isolation.
    auto invokeInterpreted = [&](const std::shared_ptr<FunctionEntry>& callee)
        -> Result<InterpValue> {
      std::vector<AlignedMem> byval_copies;
      std::vector<InterpValue> call_args = args;
      for (unsigned i = 0; i < nargs; ++i) {
        const llvm::Type* bv_ty = CB.getParamByValType(i);
        if (!bv_ty && i < callee->fn->arg_size()) {
          bv_ty = callee->fn->getParamByValType(i);
        }
        if (bv_ty) {
          size_t sz = static_cast<size_t>(
              dl.getTypeAllocSize(const_cast<llvm::Type*>(bv_ty)).getFixedValue());
          size_t al = std::max<size_t>(
              dl.getABITypeAlign(const_cast<llvm::Type*>(bv_ty)).value(), 16u);
          if (auto pa = CB.getParamAlign(i)) {
            al = std::max<size_t>(al, pa->value());
          }
          AlignedMem copy = allocAlignedZero(sz, al);
          if (copy && call_args[i].ptr && sz > 0) {
            std::memcpy(copy.get(), call_args[i].ptr, sz);
          }
          call_args[i] = InterpValue::makePointer(copy.get());
          byval_copies.push_back(std::move(copy));
        }
      }
      return executeFunctionEntry(callee, call_args, &arg_types, &CB);
    };

    // Direct call to an llvm::Function*
    if (const auto* F = llvm::dyn_cast<llvm::Function>(called_op->stripPointerCasts())) {
      std::string canon = stripVersionSuffix(F->getName());
      if (F->hasLocalLinkage() && F->hasAddressTaken()) {
        canon = makeLocalCanonicalName(frame.mod->module_id, F->getName());
      }

      // 1. Check live TrampolineTable target first so live hotswaps and Tier 1 tier-ups
      //    take effect immediately even for intra-module direct calls!
      if (trampolines) {
        if (auto slot = trampolines->lookupSlot(canon)) {
          void* target = trampolines->getTarget(*slot);
          if (target) {
            std::shared_ptr<FunctionEntry> target_entry;
            {
              std::shared_lock<std::shared_mutex> lock(mu);
              if (auto cit = closure_to_entry.find(target); cit != closure_to_entry.end()) {
                target_entry = cit->second;
              }
            }
            if (target_entry) {
              return invokeInterpreted(target_entry);
            }
            // Target is Tier 1 JIT or native code!
            return ffi.callNative(target, &CB, dl, args);
          }
        }
      }

      // 2. Same-module defined function
      if (auto lit = frame.mod->local_funcs.find(F); lit != frame.mod->local_funcs.end()) {
        return invokeInterpreted(lit->second);
      }

      // 3. Cross-module Tier 0 function
      {
        std::shared_ptr<FunctionEntry> ext_entry;
        {
          std::shared_lock<std::shared_mutex> lock(mu);
          if (auto fit = functions_by_name.find(canon); fit != functions_by_name.end()) {
            ext_entry = fit->second;
          }
        }
        if (ext_entry) {
          return invokeInterpreted(ext_entry);
        }
      }

      // 4. External native / Tier 1 symbol
      void* native_ptr = resolveExternalSymbol(canon);
      if (!native_ptr) {
        return Error::make(ErrorCode::LinkError,
                           "Unresolved external function in Tier 0: " + canon);
      }
      return ffi.callNative(native_ptr, &CB, dl, args);
    }

    // Indirect function pointer call
    auto fp_res = evalValue(called_op, frame);
    if (!fp_res.ok()) return fp_res.error();
    void* target_ptr = fp_res.value().ptr;
    if (!target_ptr) {
      return Error::make(ErrorCode::InterpError, "Indirect call through null function pointer");
    }

    // Fast-path: check if target_ptr is a known Tier 0 closure or a TrampolineTable stub
    // currently pointing to a Tier 0 closure (also preserves exact LLVM varargs!).
    std::shared_ptr<FunctionEntry> indirect_entry;
    {
      std::shared_lock<std::shared_mutex> lock(mu);
      if (auto cit = closure_to_entry.find(target_ptr); cit != closure_to_entry.end()) {
        indirect_entry = cit->second;
      } else if (trampolines) {
        if (auto sit = stub_to_slot.find(target_ptr); sit != stub_to_slot.end()) {
          void* cur_target = trampolines->getTarget(sit->second);
          if (auto cit2 = closure_to_entry.find(cur_target); cit2 != closure_to_entry.end()) {
            indirect_entry = cit2->second;
          }
        }
      }
    }
    if (indirect_entry) {
      return invokeInterpreted(indirect_entry);
    }

    return ffi.callNative(target_ptr, &CB, dl, args);
  }

  // Packs variadic arguments into x86_64 SysV overflow_arg_area (used with gp=48, fp=176).
  void packVariadicArgs(ExecFrame& frame,
                        const llvm::Function* F,
                        const std::vector<InterpValue>& args,
                        const std::vector<const llvm::Type*>* arg_types,
                        const llvm::CallBase* call_site) {
    const llvm::DataLayout& dl = *frame.dl;
    const unsigned nfixed = F->getFunctionType()->getNumParams();
    frame.va_reg_save_buf = allocAlignedZero(176, 16);
    if (args.size() <= nfixed) {
      frame.va_overflow_buf = allocAlignedZero(16, 16);
      return;
    }

    // Compute total size with SysV alignment (min 8-byte slots).
    struct SlotPlan {
      size_t offset = 0;
      size_t size = 0;
      const llvm::Type* ty = nullptr;
      const llvm::Type* byval_ty = nullptr;
    };
    std::vector<SlotPlan> plan;
    plan.reserve(args.size() - nfixed);
    size_t total = 0;

    for (size_t i = nfixed; i < args.size(); ++i) {
      SlotPlan sp;
      if (call_site && i < call_site->arg_size()) {
        sp.byval_ty = call_site->getParamByValType(static_cast<unsigned>(i));
      }
      if (arg_types && i < arg_types->size()) {
        sp.ty = (*arg_types)[i];
      }
      size_t align = 8;
      if (sp.byval_ty) {
        sp.size = static_cast<size_t>(
            dl.getTypeAllocSize(const_cast<llvm::Type*>(sp.byval_ty)).getFixedValue());
        align = std::max<size_t>(
            8, dl.getABITypeAlign(const_cast<llvm::Type*>(sp.byval_ty)).value());
      } else if (sp.ty) {
        sp.size = static_cast<size_t>(
            dl.getTypeAllocSize(const_cast<llvm::Type*>(sp.ty)).getFixedValue());
        align = std::max<size_t>(8, dl.getABITypeAlign(const_cast<llvm::Type*>(sp.ty)).value());
      } else {
        if (args[i].tag == InterpValue::Tag::Aggregate) {
          sp.size = args[i].bytes.size();
        } else if (args[i].tag == InterpValue::Tag::Int && args[i].bit_width > 64) {
          sp.size = args[i].bytes.size();
        } else {
          sp.size = 8;
        }
      }
      total = alignUp(total, align);
      sp.offset = total;
      total += alignUp(std::max<size_t>(sp.size, 8), 8);
      plan.push_back(sp);
    }

    frame.va_overflow_buf = allocAlignedZero(std::max<size_t>(total, 16), 16);
    uint8_t* dst_base = frame.va_overflow_buf.get();
    for (size_t k = 0; k < plan.size(); ++k) {
      const size_t i = nfixed + k;
      const SlotPlan& sp = plan[k];
      uint8_t* slot = dst_base + sp.offset;
      if (sp.byval_ty) {
        if (args[i].ptr && sp.size > 0) {
          std::memcpy(slot, args[i].ptr, sp.size);
        }
      } else if (sp.ty) {
        if (sp.ty->isIntegerTy() && sp.ty->getIntegerBitWidth() <= 64) {
          uint64_t v = args[i].asU64();
          std::memcpy(slot, &v, sizeof(v));
        } else if (sp.ty->isFloatTy()) {
          // Promote float to double per C vararg convention if caller passed unpromoted float
          double d = static_cast<double>(args[i].f32);
          std::memcpy(slot, &d, sizeof(d));
        } else {
          storeValueToMemory(args[i], sp.ty, slot, dl);
        }
      } else {
        switch (args[i].tag) {
          case InterpValue::Tag::Float: {
            double d = static_cast<double>(args[i].f32);
            std::memcpy(slot, &d, sizeof(d));
            break;
          }
          case InterpValue::Tag::Double:
            std::memcpy(slot, &args[i].f64, sizeof(double));
            break;
          case InterpValue::Tag::Pointer:
            std::memcpy(slot, &args[i].ptr, sizeof(void*));
            break;
          case InterpValue::Tag::Int:
            if (args[i].bit_width <= 64) {
              uint64_t v = args[i].asU64();
              std::memcpy(slot, &v, sizeof(v));
            } else {
              std::memcpy(slot, args[i].bytes.data(), args[i].bytes.size());
            }
            break;
          case InterpValue::Tag::Aggregate:
            if (!args[i].bytes.empty()) {
              std::memcpy(slot, args[i].bytes.data(), args[i].bytes.size());
            }
            break;
          case InterpValue::Tag::Void:
            break;
        }
      }
    }
  }

  Result<InterpValue> executeFunctionEntry(const std::shared_ptr<FunctionEntry>& entry,
                                           const std::vector<InterpValue>& args,
                                           const std::vector<const llvm::Type*>* arg_types,
                                           const llvm::CallBase* call_site) {
    if (!entry || !entry->fn || !entry->module) {
      return Error::make(ErrorCode::InternalError, "Invalid Tier 0 FunctionEntry");
    }

    // Active-frame refcounting: prevents EpochReclaimer from freeing this module while executing!
    hotswap::EpochReclaimer::Tier0FrameGuard reclaimer_guard(reclaimer, entry->resource_handle);
    struct LocalFrameCountGuard {
      std::atomic<uint32_t>& counter;
      explicit LocalFrameCountGuard(std::atomic<uint32_t>& c) : counter(c) {
        counter.fetch_add(1, std::memory_order_acq_rel);
      }
      ~LocalFrameCountGuard() { counter.fetch_sub(1, std::memory_order_acq_rel); }
    } local_guard(entry->module->active_frames);

    total_calls.fetch_add(1, std::memory_order_relaxed);
    const uint64_t count = entry->call_count.fetch_add(1, std::memory_order_relaxed) + 1;

    // InlineAsm detection -> Tier 1 fallback callback (or clear error if disabled).
    if (entry->has_inline_asm) {
      if (!cfg.allow_jit_fallback_from_tier0) {
        return Error::make(
            ErrorCode::Unsupported,
            "Function '" + entry->canonical_name +
                "' uses InlineAsm and Tier 1 fallback from Tier 0 is disabled");
      }
      InlineAsmFallbackCallback asm_cb;
      TierUpCallback tu_cb;
      {
        std::shared_lock<std::shared_mutex> lock(mu);
        asm_cb = inline_asm_fallback_cb;
        tu_cb = tier_up_cb;
      }
      const llvm::DataLayout& dl = entry->module->mod->getDataLayout();
      if (asm_cb) {
        auto fb = asm_cb(entry->canonical_name, entry->module->module_id);
        if (!fb.ok()) return fb.error();
        if (!fb.value()) {
          return Error::make(ErrorCode::CompileError,
                             "InlineAsm Tier 1 fallback returned null pointer for '" +
                                 entry->canonical_name + "'");
        }
        return call_site ? ffi.callNative(fb.value(), call_site, dl, args)
                         : ffi.callNative(fb.value(), entry->fn, dl, args);
      }
      if (tu_cb && trampolines) {
        tu_cb(entry->canonical_name, entry->module->module_id);
        if (auto slot = trampolines->lookupSlot(entry->canonical_name)) {
          void* target = trampolines->getTarget(*slot);
          if (target && target != entry->closure_ptr) {
            return call_site ? ffi.callNative(target, call_site, dl, args)
                             : ffi.callNative(target, entry->fn, dl, args);
          }
        }
      }
      return Error::make(
          ErrorCode::Unsupported,
          "Function '" + entry->canonical_name +
              "' uses InlineAsm and no Tier 1 fallback callback is configured");
    }

    // Hotness-driven tier-up notification under --tier=auto.
    if (cfg.tier_policy == TierPolicy::Auto && count >= cfg.tier0_hot_threshold) {
      if (!entry->tier_up_requested.exchange(true, std::memory_order_acq_rel)) {
        TierUpCallback cb;
        {
          std::shared_lock<std::shared_mutex> lock(mu);
          cb = tier_up_cb;
        }
        if (cb) {
          cb(entry->canonical_name, entry->module->module_id);
        }
      }
    }

    const llvm::Function* F = entry->fn;
    const llvm::DataLayout& dl = entry->module->mod->getDataLayout();
    const unsigned nfixed = F->getFunctionType()->getNumParams();
    if (!F->isVarArg() && args.size() != nfixed) {
      return Error::make(ErrorCode::InvalidArgument,
                         "Function '" + entry->canonical_name + "' expects " +
                             std::to_string(nfixed) + " args, got " +
                             std::to_string(args.size()));
    }
    if (F->isVarArg() && args.size() < nfixed) {
      return Error::make(ErrorCode::InvalidArgument,
                         "Variadic function '" + entry->canonical_name + "' expects at least " +
                             std::to_string(nfixed) + " args, got " +
                             std::to_string(args.size()));
    }

    ExecFrame frame;
    frame.mod = entry->module;
    frame.fn = F;
    frame.dl = &dl;
    frame.trace_enabled = shouldTraceFunction(entry->canonical_name);

    unsigned arg_idx = 0;
    for (const llvm::Argument& arg : F->args()) {
      frame.values[&arg] = args[arg_idx++];
    }
    if (F->isVarArg()) {
      packVariadicArgs(frame, F, args, arg_types, call_site);
    }

    if (frame.trace_enabled) {
      std::fprintf(stderr, "[llvmvm:trace] ENTER %s(", entry->canonical_name.c_str());
      for (size_t i = 0; i < args.size(); ++i) {
        if (i > 0) std::fprintf(stderr, ", ");
        std::string s = args[i].toString();
        std::fprintf(stderr, "%s", s.c_str());
      }
      std::fprintf(stderr, ")\n");
      std::fflush(stderr);
    }

    const llvm::BasicBlock* prev_bb = nullptr;
    const llvm::BasicBlock* cur_bb = &F->getEntryBlock();

    while (true) {
      // Phase 1 of BasicBlock entry: evaluate ALL PHI nodes simultaneously!
      std::vector<std::pair<const llvm::PHINode*, InterpValue>> phi_updates;
      auto inst_it = cur_bb->begin();
      while (inst_it != cur_bb->end()) {
        const auto* phi = llvm::dyn_cast<llvm::PHINode>(&*inst_it);
        if (!phi) break;
        if (!prev_bb) {
          return Error::make(ErrorCode::InterpError, "PHI node in function entry block");
        }
        const llvm::Value* incoming = phi->getIncomingValueForBlock(prev_bb);
        auto v = evalValue(incoming, frame);
        if (!v.ok()) return v.error();
        phi_updates.emplace_back(phi, std::move(v.value()));
        total_instructions.fetch_add(1, std::memory_order_relaxed);
        ++inst_it;
      }
      for (auto& [phi, val] : phi_updates) {
        frame.values[phi] = std::move(val);
      }

      // Phase 2: execute remaining instructions in the basic block.
      for (; inst_it != cur_bb->end(); ++inst_it) {
        const llvm::Instruction& I = *inst_it;
        total_instructions.fetch_add(1, std::memory_order_relaxed);

        if (frame.trace_enabled) {
          std::string ir_line;
          llvm::raw_string_ostream os(ir_line);
          I.print(os);
          std::fprintf(stderr, "[llvmvm:trace]  %s\n", ir_line.c_str());
        }

        const unsigned opc = I.getOpcode();
        switch (opc) {
          // ---- Terminators ----
          case llvm::Instruction::Ret: {
            const auto& RI = llvm::cast<llvm::ReturnInst>(I);
            InterpValue rv = InterpValue::makeVoid();
            if (const llvm::Value* ret_v = RI.getReturnValue()) {
              auto res = evalValue(ret_v, frame);
              if (!res.ok()) return res.error();
              rv = std::move(res.value());
            }
            if (frame.trace_enabled) {
              std::string s = rv.toString(F->getReturnType());
              std::fprintf(stderr, "[llvmvm:trace] LEAVE %s -> %s\n",
                           entry->canonical_name.c_str(), s.c_str());
              std::fflush(stderr);
            }
            return rv;
          }

          case llvm::Instruction::Br: {
            const auto& BI = llvm::cast<llvm::BranchInst>(I);
            prev_bb = cur_bb;
            if (BI.isUnconditional()) {
              cur_bb = BI.getSuccessor(0);
            } else {
              auto cond = evalValue(BI.getCondition(), frame);
              if (!cond.ok()) return cond.error();
              cur_bb = BI.getSuccessor(cond.value().asBool() ? 0 : 1);
            }
            goto next_block;
          }

          case llvm::Instruction::Switch: {
            const auto& SI = llvm::cast<llvm::SwitchInst>(I);
            auto cond = evalValue(SI.getCondition(), frame);
            if (!cond.ok()) return cond.error();
            unsigned bits = SI.getCondition()->getType()->getIntegerBitWidth();
            llvm::APInt cval = cond.value().toAPInt(bits);
            const llvm::BasicBlock* dest = SI.getDefaultDest();
            for (const auto& c : SI.cases()) {
              if (c.getCaseValue()->getValue() == cval) {
                dest = c.getCaseSuccessor();
                break;
              }
            }
            prev_bb = cur_bb;
            cur_bb = dest;
            goto next_block;
          }

          case llvm::Instruction::IndirectBr: {
            const auto& IBI = llvm::cast<llvm::IndirectBrInst>(I);
            auto addr = evalValue(IBI.getAddress(), frame);
            if (!addr.ok()) return addr.error();
            const auto* dest = static_cast<const llvm::BasicBlock*>(addr.value().ptr);
            bool valid = false;
            for (unsigned i = 0; i < IBI.getNumDestinations(); ++i) {
              if (IBI.getDestination(i) == dest) {
                valid = true;
                break;
              }
            }
            if (!valid || !dest) {
              return Error::make(ErrorCode::InterpError, "indirectbr target is not a valid successor");
            }
            prev_bb = cur_bb;
            cur_bb = dest;
            goto next_block;
          }

          case llvm::Instruction::Invoke: {
            const auto& II = llvm::cast<llvm::InvokeInst>(I);
            try {
              auto res = executeCallBase(II, frame);
              if (!res.ok()) return res.error();
              if (!II.getType()->isVoidTy()) {
                frame.values[&II] = std::move(res.value());
              }
              prev_bb = cur_bb;
              cur_bb = II.getNormalDest();
              goto next_block;
            } catch (const Tier0UnwindException& ex) {
              frame.has_active_exception = true;
              frame.active_exception = ex;
              prev_bb = cur_bb;
              cur_bb = II.getUnwindDest();
              goto next_block;
            } catch (...) {
              frame.has_active_exception = true;
              frame.active_exception.exception_obj = nullptr;
              frame.active_exception.selector = 1;
              frame.active_exception.cpp_exception = std::current_exception();
              prev_bb = cur_bb;
              cur_bb = II.getUnwindDest();
              goto next_block;
            }
          }

          case llvm::Instruction::LandingPad: {
            const auto& LP = llvm::cast<llvm::LandingPadInst>(I);
            llvm::Type* lp_ty = LP.getType();
            InterpValue out = InterpValue::makeZero(lp_ty, dl);
            void* exc_ptr = frame.has_active_exception ? frame.active_exception.exception_obj
                                                       : nullptr;
            int32_t sel = frame.has_active_exception ? frame.active_exception.selector : 1;
            if (auto* st = llvm::dyn_cast<llvm::StructType>(lp_ty)) {
              if (st->getNumElements() >= 1 && st->getElementType(0)->isPointerTy()) {
                out = insertAggregateValue(out, InterpValue::makePointer(exc_ptr), st, {0}, dl);
              }
              if (st->getNumElements() >= 2 && st->getElementType(1)->isIntegerTy()) {
                unsigned sbits = st->getElementType(1)->getIntegerBitWidth();
                out = insertAggregateValue(
                    out, InterpValue::makeInt(static_cast<uint64_t>(sel), sbits), st, {1}, dl);
              }
            } else if (lp_ty->isPointerTy()) {
              out = InterpValue::makePointer(exc_ptr);
            }
            frame.values[&LP] = std::move(out);
            break;
          }

          case llvm::Instruction::Resume: {
            const auto& RI = llvm::cast<llvm::ResumeInst>(I);
            auto val = evalValue(RI.getValue(), frame);
            if (!val.ok()) return val.error();
            if (frame.has_active_exception && frame.active_exception.cpp_exception) {
              std::rethrow_exception(frame.active_exception.cpp_exception);
            }
            Tier0UnwindException ex;
            if (const auto* st = llvm::dyn_cast<llvm::StructType>(RI.getValue()->getType())) {
              if (st->getNumElements() >= 1) {
                ex.exception_obj = extractAggregateValue(val.value(), st, {0}, dl).ptr;
              }
              if (st->getNumElements() >= 2) {
                ex.selector =
                    static_cast<int32_t>(extractAggregateValue(val.value(), st, {1}, dl).asS64());
              }
            }
            throw ex;
          }

          case llvm::Instruction::Unreachable:
            return Error::make(ErrorCode::InterpError,
                               "Executed unreachable instruction in '" +
                                   entry->canonical_name + "'");

          case llvm::Instruction::CallBr: {
            const auto& CBI = llvm::cast<llvm::CallBrInst>(I);
            auto res = executeCallBase(CBI, frame);
            if (!res.ok()) return res.error();
            if (!CBI.getType()->isVoidTy()) {
              frame.values[&CBI] = std::move(res.value());
            }
            prev_bb = cur_bb;
            cur_bb = CBI.getDefaultDest();
            goto next_block;
          }

          // ---- Unary ----
          case llvm::Instruction::FNeg: {
            auto op = evalValue(I.getOperand(0), frame);
            if (!op.ok()) return op.error();
            llvm::Type* ty = I.getType();
            if (const auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(ty)) {
              InterpValue out = InterpValue::makeZero(vt, dl);
              llvm::Type* et = vt->getElementType();
              for (uint64_t i = 0; i < vt->getNumElements(); ++i) {
                llvm::APFloat ap = extractVectorElement(op.value(), vt, i, dl).toAPFloat(et);
                ap.changeSign();
                out = insertVectorElement(out, InterpValue::makeAPFloat(ap, et), vt, i, dl);
              }
              frame.values[&I] = std::move(out);
            } else if (ty->isFloatTy()) {
              frame.values[&I] = InterpValue::makeFloat(-op.value().f32);
            } else if (ty->isDoubleTy()) {
              frame.values[&I] = InterpValue::makeDouble(-op.value().f64);
            } else {
              llvm::APFloat ap = op.value().toAPFloat(ty);
              ap.changeSign();
              frame.values[&I] = InterpValue::makeAPFloat(ap, ty);
            }
            break;
          }

          // ---- Binary Arithmetic & Bitwise ----
          case llvm::Instruction::Add:
          case llvm::Instruction::FAdd:
          case llvm::Instruction::Sub:
          case llvm::Instruction::FSub:
          case llvm::Instruction::Mul:
          case llvm::Instruction::FMul:
          case llvm::Instruction::UDiv:
          case llvm::Instruction::SDiv:
          case llvm::Instruction::FDiv:
          case llvm::Instruction::URem:
          case llvm::Instruction::SRem:
          case llvm::Instruction::FRem:
          case llvm::Instruction::Shl:
          case llvm::Instruction::LShr:
          case llvm::Instruction::AShr:
          case llvm::Instruction::And:
          case llvm::Instruction::Or:
          case llvm::Instruction::Xor: {
            auto lhs = evalValue(I.getOperand(0), frame);
            auto rhs = evalValue(I.getOperand(1), frame);
            if (!lhs.ok()) return lhs.error();
            if (!rhs.ok()) return rhs.error();
            auto res = evalBinaryOp(opc, lhs.value(), rhs.value(), I.getType(), dl);
            if (!res.ok()) return res.error();
            frame.values[&I] = std::move(res.value());
            break;
          }

          // ---- Memory & Atomics ----
          case llvm::Instruction::Alloca: {
            const auto& AI = llvm::cast<llvm::AllocaInst>(I);
            auto cnt = evalValue(AI.getArraySize(), frame);
            if (!cnt.ok()) return cnt.error();
            const uint64_t elem_sz = dl.getTypeAllocSize(AI.getAllocatedType()).getFixedValue();
            const size_t total_sz = std::max<size_t>(1, static_cast<size_t>(cnt.value().asU64() * elem_sz));
            const size_t align = std::max<size_t>(AI.getAlign().value(), alignof(std::max_align_t));
            AlignedMem buf = allocAlignedZero(total_sz, align);
            if (!buf) {
              return Error::make(ErrorCode::InternalError, "alloca failed to allocate host memory");
            }
            void* p = buf.get();
            frame.allocas.push_back(std::move(buf));
            frame.values[&AI] = InterpValue::makePointer(p);
            break;
          }

          case llvm::Instruction::Load: {
            const auto& LI = llvm::cast<llvm::LoadInst>(I);
            auto ptr_res = evalValue(LI.getPointerOperand(), frame);
            if (!ptr_res.ok()) return ptr_res.error();
            void* addr = ptr_res.value().ptr;
            if (!addr) {
              return Error::make(ErrorCode::InterpError, "Null pointer dereference on load");
            }
            if (LI.isAtomic()) {
              frame.values[&LI] = atomicLoadMem(LI.getType(), addr, LI.getOrdering(), dl);
            } else if (LI.isVolatile()) {
              frame.values[&LI] = volatileLoad(LI.getType(), addr, dl);
            } else {
              frame.values[&LI] = loadValueFromMemory(LI.getType(), addr, dl);
            }
            break;
          }

          case llvm::Instruction::Store: {
            const auto& SI = llvm::cast<llvm::StoreInst>(I);
            auto val_res = evalValue(SI.getValueOperand(), frame);
            auto ptr_res = evalValue(SI.getPointerOperand(), frame);
            if (!val_res.ok()) return val_res.error();
            if (!ptr_res.ok()) return ptr_res.error();
            void* addr = ptr_res.value().ptr;
            if (!addr) {
              return Error::make(ErrorCode::InterpError, "Null pointer dereference on store");
            }
            llvm::Type* val_ty = SI.getValueOperand()->getType();
            if (SI.isAtomic()) {
              atomicStoreMem(val_res.value(), val_ty, addr, SI.getOrdering(), dl);
            } else if (SI.isVolatile()) {
              volatileStore(val_res.value(), val_ty, addr, dl);
            } else {
              storeValueToMemory(val_res.value(), val_ty, addr, dl);
            }
            break;
          }

          case llvm::Instruction::GetElementPtr: {
            const auto& GEP = llvm::cast<llvm::GetElementPtrInst>(I);
            auto base_res = evalValue(GEP.getPointerOperand(), frame);
            if (!base_res.ok()) return base_res.error();
            llvm::Type* src_ty = GEP.getSourceElementType();

            if (const auto* rvt = llvm::dyn_cast<llvm::FixedVectorType>(GEP.getType())) {
              const uint64_t n = rvt->getNumElements();
              InterpValue out = InterpValue::makeZero(rvt, dl);
              std::vector<InterpValue> idx_vals;
              idx_vals.reserve(GEP.getNumIndices());
              for (const llvm::Value* idx_v : GEP.indices()) {
                auto ir = evalValue(idx_v, frame);
                if (!ir.ok()) return ir.error();
                idx_vals.push_back(std::move(ir.value()));
              }
              for (uint64_t lane = 0; lane < n; ++lane) {
                void* bp = nullptr;
                if (const auto* bvt =
                        llvm::dyn_cast<llvm::FixedVectorType>(GEP.getPointerOperand()->getType())) {
                  bp = extractVectorElement(base_res.value(), bvt, lane, dl).ptr;
                } else {
                  bp = base_res.value().ptr;
                }
                std::vector<int64_t> lane_idxs;
                lane_idxs.reserve(idx_vals.size());
                size_t k = 0;
                for (const llvm::Value* idx_v : GEP.indices()) {
                  if (const auto* ivt = llvm::dyn_cast<llvm::FixedVectorType>(idx_v->getType())) {
                    lane_idxs.push_back(extractVectorElement(idx_vals[k], ivt, lane, dl).asS64());
                  } else {
                    lane_idxs.push_back(idx_vals[k].asS64());
                  }
                  ++k;
                }
                void* res_p = computeScalarGEP(bp, src_ty, lane_idxs, dl);
                out = insertVectorElement(out, InterpValue::makePointer(res_p), rvt, lane, dl);
              }
              frame.values[&GEP] = std::move(out);
            } else {
              std::vector<int64_t> indices;
              indices.reserve(GEP.getNumIndices());
              for (const llvm::Value* idx_v : GEP.indices()) {
                auto ir = evalValue(idx_v, frame);
                if (!ir.ok()) return ir.error();
                indices.push_back(ir.value().asS64());
              }
              frame.values[&GEP] = InterpValue::makePointer(
                  computeScalarGEP(base_res.value().ptr, src_ty, indices, dl));
            }
            break;
          }

          case llvm::Instruction::Fence: {
            const auto& FI = llvm::cast<llvm::FenceInst>(I);
            std::atomic_thread_fence(toStdMemOrder(FI.getOrdering()));
            break;
          }

          case llvm::Instruction::AtomicCmpXchg: {
            const auto& CX = llvm::cast<llvm::AtomicCmpXchgInst>(I);
            auto ptr_res = evalValue(CX.getPointerOperand(), frame);
            auto cmp_res = evalValue(CX.getCompareOperand(), frame);
            auto new_res = evalValue(CX.getNewValOperand(), frame);
            if (!ptr_res.ok()) return ptr_res.error();
            if (!cmp_res.ok()) return cmp_res.error();
            if (!new_res.ok()) return new_res.error();
            void* addr = ptr_res.value().ptr;
            if (!addr) {
              return Error::make(ErrorCode::InterpError, "Null pointer on cmpxchg");
            }
            llvm::Type* val_ty = CX.getCompareOperand()->getType();
            const size_t sz = static_cast<size_t>(dl.getTypeStoreSize(val_ty).getFixedValue());
            std::vector<uint8_t> cmp_bytes = valueToRawBytes(cmp_res.value(), val_ty, dl);
            std::vector<uint8_t> new_bytes = valueToRawBytes(new_res.value(), val_ty, dl);
            const int succ_ord = toGccMemOrder(CX.getSuccessOrdering());
            const int fail_ord = toGccFailureOrder(CX.getFailureOrdering(), CX.getSuccessOrdering());
            const bool weak = CX.isWeak();

            InterpValue old_val;
            bool ok = false;
            if (sz == 1) {
              uint8_t exp = cmp_bytes[0], des = new_bytes[0];
              ok = atomicCasTyped<uint8_t>(addr, exp, des, weak, succ_ord, fail_ord);
              old_val = rawBytesToValue(val_ty, &exp, 1, dl);
            } else if (sz == 2) {
              uint16_t exp = 0, des = 0;
              std::memcpy(&exp, cmp_bytes.data(), 2);
              std::memcpy(&des, new_bytes.data(), 2);
              ok = atomicCasTyped<uint16_t>(addr, exp, des, weak, succ_ord, fail_ord);
              old_val = rawBytesToValue(val_ty, reinterpret_cast<uint8_t*>(&exp), 2, dl);
            } else if (sz == 4) {
              uint32_t exp = 0, des = 0;
              std::memcpy(&exp, cmp_bytes.data(), 4);
              std::memcpy(&des, new_bytes.data(), 4);
              ok = atomicCasTyped<uint32_t>(addr, exp, des, weak, succ_ord, fail_ord);
              old_val = rawBytesToValue(val_ty, reinterpret_cast<uint8_t*>(&exp), 4, dl);
            } else if (sz == 8) {
              uint64_t exp = 0, des = 0;
              std::memcpy(&exp, cmp_bytes.data(), 8);
              std::memcpy(&des, new_bytes.data(), 8);
              ok = atomicCasTyped<uint64_t>(addr, exp, des, weak, succ_ord, fail_ord);
              old_val = rawBytesToValue(val_ty, reinterpret_cast<uint8_t*>(&exp), 8, dl);
            } else {
              std::lock_guard<std::mutex> lock(atomic128LockFor(addr));
              std::vector<uint8_t> cur(sz);
              std::memcpy(cur.data(), addr, sz);
              old_val = rawBytesToValue(val_ty, cur.data(), sz, dl);
              if (std::memcmp(cur.data(), cmp_bytes.data(), sz) == 0) {
                std::memcpy(addr, new_bytes.data(), sz);
                ok = true;
              }
            }

            llvm::Type* res_ty = CX.getType();
            InterpValue agg = InterpValue::makeZero(res_ty, dl);
            agg = insertAggregateValue(agg, old_val, res_ty, {0}, dl);
            agg = insertAggregateValue(agg, InterpValue::makeInt(ok ? 1 : 0, 1), res_ty, {1}, dl);
            frame.values[&CX] = std::move(agg);
            break;
          }

          case llvm::Instruction::AtomicRMW: {
            const auto& RMW = llvm::cast<llvm::AtomicRMWInst>(I);
            auto ptr_res = evalValue(RMW.getPointerOperand(), frame);
            auto val_res = evalValue(RMW.getValOperand(), frame);
            if (!ptr_res.ok()) return ptr_res.error();
            if (!val_res.ok()) return val_res.error();
            void* addr = ptr_res.value().ptr;
            if (!addr) {
              return Error::make(ErrorCode::InterpError, "Null pointer on atomicrmw");
            }
            llvm::Type* ty = RMW.getType();
            const size_t sz = static_cast<size_t>(dl.getTypeStoreSize(ty).getFixedValue());
            const int mo = toGccMemOrder(RMW.getOrdering());
            const int load_mo = toGccLoadOrder(RMW.getOrdering());
            const auto op = RMW.getOperation();

            auto doCasLoop = [&]<typename T>() -> InterpValue {
              T cur = __atomic_load_n(reinterpret_cast<T*>(addr), __ATOMIC_RELAXED);
              while (true) {
                InterpValue old_iv = rawBytesToValue(ty, reinterpret_cast<uint8_t*>(&cur), sizeof(T), dl);
                InterpValue next_iv = computeAtomicRMWValue(op, old_iv, val_res.value(), ty, dl);
                std::vector<uint8_t> nb = valueToRawBytes(next_iv, ty, dl);
                T des = 0;
                std::memcpy(&des, nb.data(), sizeof(T));
                if (__atomic_compare_exchange_n(
                        reinterpret_cast<T*>(addr), &cur, des, true, mo, load_mo)) {
                  return old_iv;
                }
              }
            };

            if (sz == 1) {
              frame.values[&RMW] = doCasLoop.template operator()<uint8_t>();
            } else if (sz == 2) {
              frame.values[&RMW] = doCasLoop.template operator()<uint16_t>();
            } else if (sz == 4) {
              frame.values[&RMW] = doCasLoop.template operator()<uint32_t>();
            } else if (sz == 8) {
              frame.values[&RMW] = doCasLoop.template operator()<uint64_t>();
            } else {
              std::lock_guard<std::mutex> lock(atomic128LockFor(addr));
              InterpValue old_iv = loadValueFromMemory(ty, addr, dl);
              InterpValue next_iv = computeAtomicRMWValue(op, old_iv, val_res.value(), ty, dl);
              storeValueToMemory(next_iv, ty, addr, dl);
              frame.values[&RMW] = std::move(old_iv);
            }
            break;
          }

          // ---- Casts ----
          case llvm::Instruction::Trunc:
          case llvm::Instruction::ZExt:
          case llvm::Instruction::SExt:
          case llvm::Instruction::FPToUI:
          case llvm::Instruction::FPToSI:
          case llvm::Instruction::UIToFP:
          case llvm::Instruction::SIToFP:
          case llvm::Instruction::FPTrunc:
          case llvm::Instruction::FPExt:
          case llvm::Instruction::PtrToInt:
          case llvm::Instruction::PtrToAddr:
          case llvm::Instruction::IntToPtr:
          case llvm::Instruction::BitCast:
          case llvm::Instruction::AddrSpaceCast: {
            auto src = evalValue(I.getOperand(0), frame);
            if (!src.ok()) return src.error();
            auto res = evalCastOp(opc, src.value(), I.getOperand(0)->getType(), I.getType(), dl);
            if (!res.ok()) return res.error();
            frame.values[&I] = std::move(res.value());
            break;
          }

          // ---- Comparisons ----
          case llvm::Instruction::ICmp: {
            const auto& IC = llvm::cast<llvm::ICmpInst>(I);
            auto lhs = evalValue(IC.getOperand(0), frame);
            auto rhs = evalValue(IC.getOperand(1), frame);
            if (!lhs.ok()) return lhs.error();
            if (!rhs.ok()) return rhs.error();
            frame.values[&IC] = evalICmp(
                IC.getPredicate(), lhs.value(), rhs.value(),
                IC.getOperand(0)->getType(), IC.getType(), dl);
            break;
          }

          case llvm::Instruction::FCmp: {
            const auto& FC = llvm::cast<llvm::FCmpInst>(I);
            auto lhs = evalValue(FC.getOperand(0), frame);
            auto rhs = evalValue(FC.getOperand(1), frame);
            if (!lhs.ok()) return lhs.error();
            if (!rhs.ok()) return rhs.error();
            frame.values[&FC] = evalFCmp(
                FC.getPredicate(), lhs.value(), rhs.value(),
                FC.getOperand(0)->getType(), FC.getType(), dl);
            break;
          }

          // ---- Select / Freeze ----
          case llvm::Instruction::Select: {
            const auto& SI = llvm::cast<llvm::SelectInst>(I);
            auto cond = evalValue(SI.getCondition(), frame);
            auto tv = evalValue(SI.getTrueValue(), frame);
            auto fv = evalValue(SI.getFalseValue(), frame);
            if (!cond.ok()) return cond.error();
            if (!tv.ok()) return tv.error();
            if (!fv.ok()) return fv.error();
            if (const auto* cvt = llvm::dyn_cast<llvm::FixedVectorType>(SI.getCondition()->getType())) {
              const auto* rvt = llvm::cast<llvm::FixedVectorType>(SI.getType());
              InterpValue out = InterpValue::makeZero(rvt, dl);
              for (uint64_t i = 0; i < rvt->getNumElements(); ++i) {
                bool c = extractVectorElement(cond.value(), cvt, i, dl).asBool();
                InterpValue e = extractVectorElement(c ? tv.value() : fv.value(), rvt, i, dl);
                out = insertVectorElement(out, e, rvt, i, dl);
              }
              frame.values[&SI] = std::move(out);
            } else {
              frame.values[&SI] = cond.value().asBool() ? std::move(tv.value()) : std::move(fv.value());
            }
            break;
          }

          case llvm::Instruction::Freeze: {
            auto op = evalValue(I.getOperand(0), frame);
            if (!op.ok()) return op.error();
            frame.values[&I] = std::move(op.value());
            break;
          }

          // ---- Call ----
          case llvm::Instruction::Call: {
            const auto& CI = llvm::cast<llvm::CallInst>(I);
            auto res = executeCallBase(CI, frame);
            if (!res.ok()) return res.error();
            if (!CI.getType()->isVoidTy()) {
              frame.values[&CI] = std::move(res.value());
            }
            break;
          }

          // ---- Aggregate & Vector Ops ----
          case llvm::Instruction::ExtractValue: {
            const auto& EV = llvm::cast<llvm::ExtractValueInst>(I);
            auto agg = evalValue(EV.getAggregateOperand(), frame);
            if (!agg.ok()) return agg.error();
            std::vector<unsigned> idxs(EV.idx_begin(), EV.idx_end());
            frame.values[&EV] =
                extractAggregateValue(agg.value(), EV.getAggregateOperand()->getType(), idxs, dl);
            break;
          }

          case llvm::Instruction::InsertValue: {
            const auto& IV = llvm::cast<llvm::InsertValueInst>(I);
            auto agg = evalValue(IV.getAggregateOperand(), frame);
            auto elem = evalValue(IV.getInsertedValueOperand(), frame);
            if (!agg.ok()) return agg.error();
            if (!elem.ok()) return elem.error();
            std::vector<unsigned> idxs(IV.idx_begin(), IV.idx_end());
            frame.values[&IV] =
                insertAggregateValue(agg.value(), elem.value(), IV.getType(), idxs, dl);
            break;
          }

          case llvm::Instruction::ExtractElement: {
            const auto& EE = llvm::cast<llvm::ExtractElementInst>(I);
            auto vec = evalValue(EE.getVectorOperand(), frame);
            auto idx = evalValue(EE.getIndexOperand(), frame);
            if (!vec.ok()) return vec.error();
            if (!idx.ok()) return idx.error();
            auto* vt = llvm::cast<llvm::FixedVectorType>(EE.getVectorOperandType());
            frame.values[&EE] = extractVectorElement(vec.value(), vt, idx.value().asU64(), dl);
            break;
          }

          case llvm::Instruction::InsertElement: {
            const auto& IE = llvm::cast<llvm::InsertElementInst>(I);
            auto vec = evalValue(IE.getOperand(0), frame);
            auto elem = evalValue(IE.getOperand(1), frame);
            auto idx = evalValue(IE.getOperand(2), frame);
            if (!vec.ok()) return vec.error();
            if (!elem.ok()) return elem.error();
            if (!idx.ok()) return idx.error();
            auto* vt = llvm::cast<llvm::FixedVectorType>(IE.getType());
            frame.values[&IE] =
                insertVectorElement(vec.value(), elem.value(), vt, idx.value().asU64(), dl);
            break;
          }

          case llvm::Instruction::ShuffleVector: {
            const auto& SV = llvm::cast<llvm::ShuffleVectorInst>(I);
            auto v1 = evalValue(SV.getOperand(0), frame);
            auto v2 = evalValue(SV.getOperand(1), frame);
            if (!v1.ok()) return v1.error();
            if (!v2.ok()) return v2.error();
            auto* in_vt = llvm::cast<llvm::FixedVectorType>(SV.getOperand(0)->getType());
            auto* out_vt = llvm::cast<llvm::FixedVectorType>(SV.getType());
            llvm::ArrayRef<int> mask = SV.getShuffleMask();
            const uint64_t n1 = in_vt->getNumElements();
            InterpValue out = InterpValue::makeZero(out_vt, dl);
            for (size_t i = 0; i < mask.size(); ++i) {
              int m = mask[i];
              InterpValue elem =
                  (m < 0)
                      ? InterpValue::makeZero(out_vt->getElementType(), dl)
                      : (static_cast<uint64_t>(m) < n1
                             ? extractVectorElement(v1.value(), in_vt, m, dl)
                             : extractVectorElement(v2.value(), in_vt, m - n1, dl));
              out = insertVectorElement(out, elem, out_vt, i, dl);
            }
            frame.values[&SV] = std::move(out);
            break;
          }

          // ---- VAArg (x86_64 SysV ABI) ----
          case llvm::Instruction::VAArg: {
            const auto& VA = llvm::cast<llvm::VAArgInst>(I);
            auto ap_res = evalValue(VA.getPointerOperand(), frame);
            if (!ap_res.ok()) return ap_res.error();
            void* ap_ptr = ap_res.value().ptr;
            if (!ap_ptr) {
              return Error::make(ErrorCode::InterpError, "va_arg on null va_list pointer");
            }
            SysVVaList ap{};
            std::memcpy(&ap, ap_ptr, sizeof(ap));
            llvm::Type* arg_ty = VA.getType();

            InterpValue loaded;
            if ((arg_ty->isPointerTy() ||
                 (arg_ty->isIntegerTy() && arg_ty->getIntegerBitWidth() <= 64)) &&
                ap.gp_offset <= 40u && ap.reg_save_area) {
              loaded = loadValueFromMemory(arg_ty, ap.reg_save_area + ap.gp_offset, dl);
              ap.gp_offset += 8u;
            } else if ((arg_ty->isFloatTy() || arg_ty->isDoubleTy()) &&
                       ap.fp_offset <= 160u && ap.reg_save_area) {
              loaded = loadValueFromMemory(arg_ty, ap.reg_save_area + ap.fp_offset, dl);
              ap.fp_offset += 16u;
            } else {
              size_t align = std::max<size_t>(8, dl.getABITypeAlign(arg_ty).value());
              uintptr_t p = reinterpret_cast<uintptr_t>(ap.overflow_arg_area);
              p = alignUp(p, align);
              loaded = loadValueFromMemory(arg_ty, reinterpret_cast<const void*>(p), dl);
              size_t sz = static_cast<size_t>(dl.getTypeAllocSize(arg_ty).getFixedValue());
              p += alignUp(std::max<size_t>(sz, 8), 8);
              ap.overflow_arg_area = reinterpret_cast<uint8_t*>(p);
            }
            std::memcpy(ap_ptr, &ap, sizeof(ap));
            frame.values[&VA] = std::move(loaded);
            break;
          }

          default:
            return Error::make(ErrorCode::Unsupported,
                               std::string("Unsupported LLVM instruction: ") + I.getOpcodeName());
        }
      }

      return Error::make(ErrorCode::InterpError, "Basic block ended without terminator");
    next_block:;
    }
  }
};

IRInterpreter::IRInterpreter(const VMConfig& cfg,
                             hotswap::TrampolineTable* trampolines,
                             hotswap::MetadataStore* metadata,
                             hotswap::EpochReclaimer* reclaimer)
    : impl_(std::make_unique<Impl>(cfg, trampolines, metadata, reclaimer)) {}

IRInterpreter::~IRInterpreter() = default;

void IRInterpreter::setSymbolResolver(SymbolAddressResolver resolver) {
  std::unique_lock<std::shared_mutex> lock(impl_->mu);
  impl_->symbol_resolver = std::move(resolver);
}

void IRInterpreter::setTierUpCallback(TierUpCallback cb) {
  std::unique_lock<std::shared_mutex> lock(impl_->mu);
  impl_->tier_up_cb = std::move(cb);
}

void IRInterpreter::setInlineAsmFallbackCallback(InlineAsmFallbackCallback cb) {
  std::unique_lock<std::shared_mutex> lock(impl_->mu);
  impl_->inline_asm_fallback_cb = std::move(cb);
}

void IRInterpreter::setTraceRegex(const std::string& regex_pattern) {
  impl_->setTraceRegex(regex_pattern);
}

Result<IRInterpreter::RegisteredModule> IRInterpreter::registerModule(
    const std::string& module_id,
    std::unique_ptr<llvm::LLVMContext> ctx,
    std::unique_ptr<llvm::Module> mod,
    GenerationId generation,
    const std::unordered_map<std::string, void*>& preserved_globals) {
  if (!ctx || !mod) {
    return Error::make(ErrorCode::InvalidArgument,
                       "IRInterpreter::registerModule: null context or module");
  }

  const hotswap::GenerationResourceHandle handle =
      kInterpHandleTag | impl_->next_handle.fetch_add(1, std::memory_order_relaxed);

  auto lm = std::make_shared<LoadedModule>();
  lm->module_id = module_id;
  lm->generation = generation;
  lm->resource_handle = handle;
  lm->ctx = std::move(ctx);
  lm->mod = std::move(mod);
  lm->ffi_bridge = &impl_->ffi;

  const llvm::DataLayout& dl = lm->mod->getDataLayout();
  RegisteredModule reg;
  reg.resource_handle = handle;

  // Pass 1: Allocate storage for all defined globals (before evaluating initializers so
  // self-referential and mutually-referential globals resolve cleanly).
  std::vector<const llvm::GlobalVariable*> to_init;
  std::vector<const llvm::GlobalVariable*> tls_to_init;
  std::vector<std::pair<std::string, void*>> global_exports;

  for (const llvm::GlobalVariable& GV : lm->mod->globals()) {
    if (GV.isDeclaration()) continue;
    const std::string gname = GV.getName().str();

    // Skip LLVM metadata-only special globals.
    if (gname == "llvm.global_ctors" || gname == "llvm.global_dtors" ||
        gname == "llvm.used" || gname == "llvm.compiler.used") {
      continue;
    }

    if (auto pit = preserved_globals.find(gname); pit != preserved_globals.end() && pit->second) {
      lm->global_addrs[&GV] = pit->second;
      if (!GV.hasLocalLinkage()) {
        global_exports.emplace_back(gname, pit->second);
      }
      continue;
    }

    const size_t sz = std::max<size_t>(
        1, static_cast<size_t>(dl.getTypeAllocSize(GV.getValueType()).getFixedValue()));
    const size_t align = std::max<size_t>(16, dl.getPreferredAlign(&GV).value());

    if (GV.isThreadLocal()) {
      TlsDescriptor desc;
      desc.id = impl_->next_tls_id.fetch_add(1, std::memory_order_relaxed);
      desc.size = sz;
      desc.align = align;
      lm->tls_vars.emplace(&GV, std::move(desc));
      if (GV.hasInitializer()) {
        tls_to_init.push_back(&GV);
      }
      continue;
    }

    AlignedMem mem = allocAlignedZero(sz, align);
    if (!mem) {
      return Error::make(ErrorCode::InternalError,
                         "Failed to allocate memory for global '" + gname + "'");
    }
    void* ptr = mem.get();
    lm->owned_globals.push_back(std::move(mem));
    lm->global_addrs[&GV] = ptr;

    if (!GV.hasLocalLinkage()) {
      global_exports.emplace_back(gname, ptr);
      reg.allocated_globals.emplace_back(gname, ptr);
    } else {
      reg.allocated_globals.emplace_back(makeLocalCanonicalName(module_id, gname), ptr);
    }

    if (GV.hasInitializer()) {
      to_init.push_back(&GV);
    }
  }

  // Pass 2: Register all defined functions and allocate executable libffi closures.
  // Collect llvm.global_ctors targets upfront so internal ctor functions always get closures.
  std::unordered_set<const llvm::Function*> ctor_funcs;
  if (const llvm::GlobalVariable* ctors_gv = lm->mod->getNamedGlobal("llvm.global_ctors")) {
    if (ctors_gv->hasInitializer()) {
      if (const auto* arr = llvm::dyn_cast<llvm::ConstantArray>(ctors_gv->getInitializer())) {
        for (unsigned i = 0; i < arr->getNumOperands(); ++i) {
          const auto* entry_c = llvm::dyn_cast<llvm::ConstantStruct>(arr->getOperand(i));
          if (!entry_c || entry_c->getNumOperands() < 2) continue;
          if (const auto* fn_c =
                  llvm::dyn_cast<llvm::Function>(entry_c->getOperand(1)->stripPointerCasts())) {
            ctor_funcs.insert(fn_c);
          }
        }
      }
    }
  }

  std::vector<std::shared_ptr<FunctionEntry>> new_entries;
  for (const llvm::Function& F : *lm->mod) {
    if (F.isDeclaration()) continue;

    auto entry = std::make_shared<FunctionEntry>();
    entry->module = lm;
    entry->fn = &F;
    entry->llvm_name = F.getName().str();
    entry->resource_handle = handle;
    entry->has_inline_asm = functionHasInlineAsm(F);

    if (F.hasLocalLinkage()) {
      entry->canonical_name = makeLocalCanonicalName(module_id, F.getName());
    } else {
      entry->canonical_name = stripVersionSuffix(F.getName());
    }

    // Allocate an executable libffi closure for every non-local function, every
    // address-taken local (static) function, and every static constructor!
    const bool needs_closure =
        !F.hasLocalLinkage() || F.hasAddressTaken() || ctor_funcs.contains(&F);
    if (needs_closure) {
      auto closure_res = impl_->ffi.createClosure(
          &F, dl,
          [impl_ptr = impl_.get(), weak_entry = std::weak_ptr<FunctionEntry>(entry)](
              const std::vector<InterpValue>& call_args) -> Result<InterpValue> {
            auto pinned = weak_entry.lock();
            if (!pinned) {
              return Error::make(ErrorCode::InternalError,
                                 "Invoked reclaimed Tier 0 closure");
            }
            return impl_ptr->executeFunctionEntry(pinned, call_args, nullptr, nullptr);
          });
      if (!closure_res.ok()) return closure_res.error();
      entry->closure_ptr = closure_res.value();
      lm->owned_closures.push_back(entry->closure_ptr);
      reg.function_closures.emplace_back(entry->canonical_name, entry->closure_ptr);

      // Reserve a canonical trampoline slot if TrampolineTable is active and this symbol
      // does not yet have one (never mutates existing slots before atomic hotswap commit),
      // so vtables and global function pointer tables initialized in Pass 3 embed StubAddrs.
      if (impl_->trampolines && impl_->trampolines->capacity() > 0 &&
          !impl_->trampolines->lookupSlot(entry->canonical_name).has_value()) {
        auto slot_res =
            impl_->trampolines->getOrCreateSlot(entry->canonical_name, entry->closure_ptr);
        if (slot_res.ok()) {
          void* stub = impl_->trampolines->getStubAddr(slot_res.value());
          std::unique_lock<std::shared_mutex> lock(impl_->mu);
          impl_->stub_to_slot[stub] = slot_res.value();
        }
      }
    }

    lm->local_funcs.emplace(&F, entry);
    new_entries.push_back(std::move(entry));
  }

  // Publish module, globals, and functions before initializing globals (so initializers
  // referencing cross-module globals/functions see this module's addresses).
  {
    std::unique_lock<std::shared_mutex> lock(impl_->mu);
    impl_->modules_by_handle.emplace(handle, lm);
    for (const auto& [gname, gptr] : global_exports) {
      impl_->global_symbol_addrs[gname] = gptr;
    }
    for (const auto& entry : new_entries) {
      if (!entry->fn->hasLocalLinkage() || entry->fn->hasAddressTaken()) {
        impl_->functions_by_name[entry->canonical_name] = entry;
      }
      if (entry->llvm_name != entry->canonical_name && !entry->fn->hasLocalLinkage()) {
        impl_->functions_by_name[entry->llvm_name] = entry;
      }
      if (entry->closure_ptr) {
        impl_->closure_to_entry[entry->closure_ptr] = entry;
      }
    }
  }

  // Pass 3: Materialize global initializers into native memory.
  for (const llvm::GlobalVariable* GV : to_init) {
    auto iv = impl_->evalConstant(GV->getInitializer(), lm.get(), dl);
    if (!iv.ok()) return iv.error();
    storeValueToMemory(iv.value(), GV->getValueType(), lm->global_addrs[GV], dl);
  }
  for (const llvm::GlobalVariable* GV : tls_to_init) {
    auto iv = impl_->evalConstant(GV->getInitializer(), lm.get(), dl);
    if (!iv.ok()) return iv.error();
    auto& desc = lm->tls_vars[GV];
    desc.init_bytes = valueToRawBytes(iv.value(), GV->getValueType(), dl);
  }

  // Pass 4: Extract llvm.global_ctors sorted by ascending priority.
  if (const llvm::GlobalVariable* ctors_gv = lm->mod->getNamedGlobal("llvm.global_ctors")) {
    if (ctors_gv->hasInitializer()) {
      if (const auto* arr = llvm::dyn_cast<llvm::ConstantArray>(ctors_gv->getInitializer())) {
        for (unsigned i = 0; i < arr->getNumOperands(); ++i) {
          const auto* entry_c = llvm::dyn_cast<llvm::ConstantStruct>(arr->getOperand(i));
          if (!entry_c || entry_c->getNumOperands() < 2) continue;
          const auto* prio_ci = llvm::dyn_cast<llvm::ConstantInt>(entry_c->getOperand(0));
          const auto* fn_c =
              llvm::dyn_cast<llvm::Function>(entry_c->getOperand(1)->stripPointerCasts());
          if (!prio_ci || !fn_c) continue;
          std::string cname = fn_c->hasLocalLinkage()
                                  ? makeLocalCanonicalName(module_id, fn_c->getName())
                                  : stripVersionSuffix(fn_c->getName());
          reg.ctors.emplace_back(static_cast<uint32_t>(prio_ci->getZExtValue()), std::move(cname));
        }
      }
    }
  }
  std::stable_sort(reg.ctors.begin(), reg.ctors.end(),
                   [](const auto& a, const auto& b) { return a.first < b.first; });

  return reg;
}

Result<InterpValue> IRInterpreter::callFunction(std::string_view canonical_name,
                                                const std::vector<InterpValue>& args) {
  std::shared_ptr<FunctionEntry> entry;
  {
    std::shared_lock<std::shared_mutex> lock(impl_->mu);
    // If TrampolineTable has a live slot pointing to a Tier 0 closure, honor that
    // committed generation (supports live hotswap and O(1) rollback seamlessly).
    if (impl_->trampolines) {
      if (auto slot = impl_->trampolines->lookupSlot(canonical_name)) {
        void* target = impl_->trampolines->getTarget(*slot);
        if (auto cit = impl_->closure_to_entry.find(target); cit != impl_->closure_to_entry.end()) {
          entry = cit->second;
        }
      }
    }
    if (!entry) {
      auto it = impl_->functions_by_name.find(std::string(canonical_name));
      if (it != impl_->functions_by_name.end()) {
        entry = it->second;
      }
    }
  }
  if (!entry) {
    return Error::make(ErrorCode::NotFound,
                       "Tier 0 function not found: " + std::string(canonical_name));
  }
  return impl_->executeFunctionEntry(entry, args, nullptr, nullptr);
}

void* IRInterpreter::getClosureForFunction(std::string_view canonical_name) const {
  std::shared_lock<std::shared_mutex> lock(impl_->mu);
  auto it = impl_->functions_by_name.find(std::string(canonical_name));
  if (it != impl_->functions_by_name.end()) {
    return it->second->closure_ptr;
  }
  return nullptr;
}

void* IRInterpreter::getGlobalAddress(std::string_view name) const {
  std::shared_lock<std::shared_mutex> lock(impl_->mu);
  auto it = impl_->global_symbol_addrs.find(std::string(name));
  if (it != impl_->global_symbol_addrs.end()) {
    return it->second;
  }
  return nullptr;
}

void IRInterpreter::reclaimModule(hotswap::GenerationResourceHandle handle) {
  if ((handle & kInterpHandleTag) == 0) return;  // Not a Tier 0 handle (e.g. JITEngine handle).
  std::shared_ptr<LoadedModule> doomed;
  {
    std::unique_lock<std::shared_mutex> lock(impl_->mu);
    auto it = impl_->modules_by_handle.find(handle);
    if (it == impl_->modules_by_handle.end()) return;
    doomed = std::move(it->second);
    impl_->modules_by_handle.erase(it);

    // Unlink closures and function table entries still pointing to this generation.
    for (void* c : doomed->owned_closures) {
      impl_->closure_to_entry.erase(c);
    }
    for (const auto& [fn_ptr, entry] : doomed->local_funcs) {
      auto fit = impl_->functions_by_name.find(entry->canonical_name);
      if (fit != impl_->functions_by_name.end() && fit->second == entry) {
        impl_->functions_by_name.erase(fit);
      }
      auto fit2 = impl_->functions_by_name.find(entry->llvm_name);
      if (fit2 != impl_->functions_by_name.end() && fit2->second == entry) {
        impl_->functions_by_name.erase(fit2);
      }
    }
  }
  // `doomed` drops out of scope outside lock; if any frame still holds a shared_ptr,
  // actual destruction defers safely until the last active frame exits!
}

FFIBridge& IRInterpreter::ffiBridge() { return impl_->ffi; }

uint64_t IRInterpreter::totalInstructionsExecuted() const {
  return impl_->total_instructions.load(std::memory_order_relaxed);
}

uint64_t IRInterpreter::totalCallsExecuted() const {
  return impl_->total_calls.load(std::memory_order_relaxed);
}

}  // namespace llvmvm::interp
