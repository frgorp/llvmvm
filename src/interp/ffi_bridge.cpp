#include "llvmvm/interp/ffi_bridge.h"

#include <ffi.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <vector>

#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Type.h>

namespace llvmvm::interp {

namespace {

struct OwnedFFIType {
  ffi_type type{};
  std::vector<ffi_type*> elements;
};

struct CachedCif {
  ffi_cif cif{};
  std::vector<ffi_type*> arg_types;
  ffi_type* ret_type = nullptr;
};

// Self-contained POD descriptor for closure arguments/return (zero dependency on llvm::Type*).
struct ValueDesc {
  InterpValue::Tag tag = InterpValue::Tag::Void;
  uint32_t bit_width = 0;
  size_t store_size = 0;
  size_t alloc_size = 0;
  bool is_byval = false;
  size_t byval_size = 0;
  size_t byval_align = 16;
  bool is_sret = false;
  bool is_empty_aggregate = false;
  bool sign_ext = false;
};

struct ClosureRecord {
  ffi_closure* closure = nullptr;
  void* code_ptr = nullptr;
  ffi_cif cif{};
  std::vector<ffi_type*> arg_ffi_types;
  ffi_type* ret_ffi_type = nullptr;
  std::vector<ValueDesc> param_descs;
  // Maps each LLVM parameter index to its FFI argument index (-1 if omitted empty struct).
  std::vector<int> llvm_to_ffi_param;
  ValueDesc ret_desc;
  int sret_llvm_idx = -1;
  int sret_ffi_idx = -1;
  FFIBridge::InterpretedInvokeFn callback;
};

struct AlignedBufferDeleter {
  void operator()(uint8_t* p) const { std::free(p); }
};
using AlignedBuf = std::unique_ptr<uint8_t[], AlignedBufferDeleter>;

AlignedBuf allocAligned(size_t size, size_t align) {
  size_t a = std::max<size_t>(align, sizeof(void*));
  // Ensure power of 2
  if ((a & (a - 1)) != 0) {
    size_t p = sizeof(void*);
    while (p < a) p <<= 1;
    a = p;
  }
  size_t sz = std::max<size_t>(size, 1);
  void* ptr = nullptr;
  if (posix_memalign(&ptr, a, sz) != 0 || !ptr) {
    return nullptr;
  }
  std::memset(ptr, 0, sz);
  return AlignedBuf(static_cast<uint8_t*>(ptr));
}

ValueDesc describeType(const llvm::Type* ty,
                       const llvm::DataLayout& dl,
                       const FFIParamAttr& attr) {
  ValueDesc d;
  d.sign_ext = attr.sign_ext;
  if (!ty || ty->isVoidTy()) {
    d.tag = InterpValue::Tag::Void;
    return d;
  }
  if (attr.byval_type) {
    d.tag = InterpValue::Tag::Pointer;
    d.bit_width = 64;
    d.store_size = sizeof(void*);
    d.alloc_size = sizeof(void*);
    d.is_byval = true;
    d.byval_size = static_cast<size_t>(
        dl.getTypeAllocSize(const_cast<llvm::Type*>(attr.byval_type)).getFixedValue());
    d.byval_align = std::max<size_t>(
        attr.byval_align ? attr.byval_align
                         : dl.getABITypeAlign(const_cast<llvm::Type*>(attr.byval_type)).value(),
        16u);
    return d;
  }
  if (attr.sret_type) {
    d.tag = InterpValue::Tag::Pointer;
    d.bit_width = 64;
    d.store_size = sizeof(void*);
    d.alloc_size = sizeof(void*);
    d.is_sret = true;
    return d;
  }
  if (ty->isIntegerTy()) {
    d.tag = InterpValue::Tag::Int;
    d.bit_width = ty->getIntegerBitWidth();
    d.store_size = static_cast<size_t>(
        dl.getTypeStoreSize(const_cast<llvm::Type*>(ty)).getFixedValue());
    d.alloc_size = static_cast<size_t>(
        dl.getTypeAllocSize(const_cast<llvm::Type*>(ty)).getFixedValue());
    return d;
  }
  if (ty->isFloatTy()) {
    d.tag = InterpValue::Tag::Float;
    d.bit_width = 32;
    d.store_size = 4;
    d.alloc_size = 4;
    return d;
  }
  if (ty->isDoubleTy()) {
    d.tag = InterpValue::Tag::Double;
    d.bit_width = 64;
    d.store_size = 8;
    d.alloc_size = 8;
    return d;
  }
  if (ty->isPointerTy()) {
    d.tag = InterpValue::Tag::Pointer;
    d.bit_width = 64;
    d.store_size = sizeof(void*);
    d.alloc_size = sizeof(void*);
    return d;
  }
  d.tag = InterpValue::Tag::Aggregate;
  d.store_size = static_cast<size_t>(
      dl.getTypeStoreSize(const_cast<llvm::Type*>(ty)).getFixedValue());
  d.alloc_size = static_cast<size_t>(
      dl.getTypeAllocSize(const_cast<llvm::Type*>(ty)).getFixedValue());
  d.bit_width = static_cast<uint32_t>(
      dl.getTypeSizeInBits(const_cast<llvm::Type*>(ty)).getFixedValue());
  if (d.alloc_size == 0) {
    d.is_empty_aggregate = true;
  }
  return d;
}

std::string buildTypeKey(const llvm::Type* ty,
                         const llvm::DataLayout& dl,
                         bool sign_ext) {
  if (!ty || ty->isVoidTy()) return "void";
  if (ty->isIntegerTy()) {
    return (sign_ext ? "s" : "u") + std::to_string(ty->getIntegerBitWidth());
  }
  if (ty->isFloatTy()) return "f32";
  if (ty->isDoubleTy()) return "f64";
  if (ty->isHalfTy()) return "f16";
  if (ty->isBFloatTy()) return "bf16";
  if (ty->isX86_FP80Ty()) return "f80";
  if (ty->isFP128Ty()) return "f128";
  if (ty->isPointerTy()) return "ptr";
  if (const auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(ty)) {
    return "<" + std::to_string(vt->getNumElements()) + "x" +
           buildTypeKey(vt->getElementType(), dl, false) + ">";
  }
  if (const auto* at = llvm::dyn_cast<llvm::ArrayType>(ty)) {
    return "[" + std::to_string(at->getNumElements()) + "x" +
           buildTypeKey(at->getElementType(), dl, false) + "]";
  }
  if (const auto* st = llvm::dyn_cast<llvm::StructType>(ty)) {
    std::ostringstream oss;
    oss << (st->isPacked() ? "<{" : "{");
    for (unsigned i = 0; i < st->getNumElements(); ++i) {
      if (i > 0) oss << ",";
      oss << buildTypeKey(st->getElementType(i), dl, false);
    }
    oss << (st->isPacked() ? "}>" : "}");
    // Include alloc size to differentiate layout nuances
    oss << "@" << dl.getTypeAllocSize(const_cast<llvm::StructType*>(st)).getFixedValue();
    return oss.str();
  }
  return "raw" + std::to_string(
                     dl.getTypeAllocSize(const_cast<llvm::Type*>(ty)).getFixedValue());
}

void closureTrampoline(ffi_cif* /*cif*/, void* ret, void** args, void* user_data) {
  auto* rec = static_cast<ClosureRecord*>(user_data);

  std::vector<InterpValue> interp_args;
  interp_args.reserve(rec->param_descs.size());
  // Keep byval local copies alive for the duration of the Tier 0 call.
  std::vector<AlignedBuf> byval_copies;

  void* captured_sret_ptr = nullptr;
  if (rec->sret_ffi_idx >= 0) {
    std::memcpy(&captured_sret_ptr, args[rec->sret_ffi_idx], sizeof(void*));
  }

  for (size_t i = 0; i < rec->param_descs.size(); ++i) {
    const ValueDesc& d = rec->param_descs[i];
    const int ffi_idx = rec->llvm_to_ffi_param[i];
    if (d.is_empty_aggregate || ffi_idx < 0) {
      interp_args.push_back(InterpValue::makeAggregate({}));
      continue;
    }
    void* arg_ptr = args[ffi_idx];
    if (d.is_byval) {
      // libffi hands us a pointer directly to the by-value struct copy on the stack.
      // Copy into an aligned buffer owned by this frame so callee mutations are isolated.
      AlignedBuf copy = allocAligned(d.byval_size, d.byval_align);
      if (copy && d.byval_size > 0) {
        std::memcpy(copy.get(), arg_ptr, d.byval_size);
      }
      void* p = copy.get();
      byval_copies.push_back(std::move(copy));
      interp_args.push_back(InterpValue::makePointer(p));
      continue;
    }
    switch (d.tag) {
      case InterpValue::Tag::Void:
        interp_args.push_back(InterpValue::makeVoid());
        break;
      case InterpValue::Tag::Int: {
        if (d.bit_width <= 64) {
          uint64_t v = 0;
          size_t copy_sz = std::min<size_t>(d.store_size, sizeof(v));
          std::memcpy(&v, arg_ptr, copy_sz);
          interp_args.push_back(InterpValue::makeInt(v, d.bit_width));
        } else {
          InterpValue iv;
          iv.tag = InterpValue::Tag::Int;
          iv.bit_width = d.bit_width;
          iv.bytes.assign(d.store_size, 0);
          std::memcpy(iv.bytes.data(), arg_ptr, d.store_size);
          iv.u64 = 0;
          std::memcpy(&iv.u64, iv.bytes.data(), std::min(iv.bytes.size(), sizeof(iv.u64)));
          interp_args.push_back(std::move(iv));
        }
        break;
      }
      case InterpValue::Tag::Float: {
        float f = 0.0f;
        std::memcpy(&f, arg_ptr, sizeof(f));
        interp_args.push_back(InterpValue::makeFloat(f));
        break;
      }
      case InterpValue::Tag::Double: {
        double dbl = 0.0;
        std::memcpy(&dbl, arg_ptr, sizeof(dbl));
        interp_args.push_back(InterpValue::makeDouble(dbl));
        break;
      }
      case InterpValue::Tag::Pointer: {
        void* p = nullptr;
        std::memcpy(&p, arg_ptr, sizeof(p));
        interp_args.push_back(InterpValue::makePointer(p));
        break;
      }
      case InterpValue::Tag::Aggregate: {
        std::vector<uint8_t> raw(d.alloc_size, 0);
        if (d.alloc_size > 0) {
          std::memcpy(raw.data(), arg_ptr, d.alloc_size);
        }
        InterpValue iv = InterpValue::makeAggregate(std::move(raw));
        iv.bit_width = d.bit_width;
        interp_args.push_back(std::move(iv));
        break;
      }
    }
  }

  // Invoke Tier 0 interpreter (C++ exceptions from `resume` propagate naturally).
  Result<InterpValue> res = rec->callback(interp_args);

  if (rec->sret_llvm_idx >= 0) {
    // x86_64 SysV ABI Rule 2: return the sret buffer pointer in %rax.
    if (ret) {
      std::memcpy(ret, &captured_sret_ptr, sizeof(void*));
    }
    return;
  }

  if (!res.ok()) {
    std::fprintf(stderr, "[llvmvm:ffi] Tier 0 closure error: %s\n",
                 res.error().message.c_str());
    if (ret && rec->ret_ffi_type && rec->ret_ffi_type != &ffi_type_void) {
      std::memset(ret, 0, std::max<size_t>(sizeof(ffi_arg), rec->ret_ffi_type->size));
    }
    return;
  }

  const InterpValue& rv = res.value();
  const ValueDesc& rd = rec->ret_desc;
  if (!ret || rd.tag == InterpValue::Tag::Void || rd.is_empty_aggregate) {
    return;
  }

  switch (rd.tag) {
    case InterpValue::Tag::Void:
      break;
    case InterpValue::Tag::Int: {
      if (rd.bit_width <= 64) {
        if (rd.sign_ext) {
          ffi_sarg v = static_cast<ffi_sarg>(rv.asS64());
          std::memcpy(ret, &v, sizeof(v));
        } else {
          ffi_arg v = static_cast<ffi_arg>(rv.asU64());
          std::memcpy(ret, &v, sizeof(v));
        }
      } else {
        size_t out_sz = rec->ret_ffi_type ? rec->ret_ffi_type->size : rd.store_size;
        std::memset(ret, 0, out_sz);
        if (!rv.bytes.empty()) {
          std::memcpy(ret, rv.bytes.data(), std::min(out_sz, rv.bytes.size()));
        }
      }
      break;
    }
    case InterpValue::Tag::Float: {
      std::memcpy(ret, &rv.f32, sizeof(float));
      break;
    }
    case InterpValue::Tag::Double: {
      std::memcpy(ret, &rv.f64, sizeof(double));
      break;
    }
    case InterpValue::Tag::Pointer: {
      std::memcpy(ret, &rv.ptr, sizeof(void*));
      break;
    }
    case InterpValue::Tag::Aggregate: {
      size_t out_sz = rec->ret_ffi_type ? rec->ret_ffi_type->size : rd.alloc_size;
      std::memset(ret, 0, out_sz);
      if (!rv.bytes.empty()) {
        std::memcpy(ret, rv.bytes.data(), std::min(out_sz, rv.bytes.size()));
      }
      break;
    }
  }
}

}  // namespace

struct FFIBridge::Impl {
  std::mutex mu;
  std::unordered_map<std::string, std::unique_ptr<OwnedFFIType>> type_cache;
  std::unordered_map<std::string, std::unique_ptr<CachedCif>> cif_cache;
  std::unordered_map<void*, std::unique_ptr<ClosureRecord>> closures;

  ~Impl() {
    for (auto& [code_ptr, rec] : closures) {
      if (rec && rec->closure) {
        ffi_closure_free(rec->closure);
        rec->closure = nullptr;
      }
    }
    closures.clear();
  }

  // Must be called with `mu` locked.
  ffi_type* makeByteArrayStructLocked(size_t nbytes) {
    if (nbytes == 0) return &ffi_type_void;
    std::string key = "__bytes_" + std::to_string(nbytes);
    auto it = type_cache.find(key);
    if (it != type_cache.end()) return &it->second->type;

    auto owned = std::make_unique<OwnedFFIType>();
    owned->elements.assign(nbytes + 1, &ffi_type_uint8);
    owned->elements.back() = nullptr;
    owned->type.size = 0;
    owned->type.alignment = 0;
    owned->type.type = FFI_TYPE_STRUCT;
    owned->type.elements = owned->elements.data();
    ffi_type* ptr = &owned->type;
    type_cache.emplace(std::move(key), std::move(owned));
    return ptr;
  }

  // Flattens aggregate leaf fields into `out_elems` so libffi never sees 0-element structs
  // or unsupported nested array types. Must be called with `mu` locked.
  void appendFlattenedElementsLocked(const llvm::Type* ty,
                                     const llvm::DataLayout& dl,
                                     std::vector<ffi_type*>& out_elems) {
    if (!ty || ty->isVoidTy()) return;
    if (const auto* at = llvm::dyn_cast<llvm::ArrayType>(ty)) {
      const uint64_t n = at->getNumElements();
      llvm::Type* et = at->getElementType();
      if (n == 0) return;
      for (uint64_t i = 0; i < n; ++i) {
        appendFlattenedElementsLocked(et, dl, out_elems);
      }
      return;
    }
    if (const auto* st = llvm::dyn_cast<llvm::StructType>(ty)) {
      const size_t alloc_sz = static_cast<size_t>(
          dl.getTypeAllocSize(const_cast<llvm::StructType*>(st)).getFixedValue());
      if (alloc_sz == 0) return;
      ffi_type* sub = getOrBuildFFITypeLocked(st, dl, false);
      if (sub && sub != &ffi_type_void) {
        out_elems.push_back(sub);
      }
      return;
    }
    ffi_type* ft = getOrBuildFFITypeLocked(ty, dl, false);
    if (ft && ft != &ffi_type_void) {
      out_elems.push_back(ft);
    }
  }

  // Must be called with `mu` locked.
  ffi_type* getOrBuildFFITypeLocked(const llvm::Type* ty,
                                    const llvm::DataLayout& dl,
                                    bool sign_ext) {
    if (!ty || ty->isVoidTy()) return &ffi_type_void;

    if (ty->isIntegerTy()) {
      const unsigned bits = ty->getIntegerBitWidth();
      if (bits <= 8) return sign_ext ? &ffi_type_sint8 : &ffi_type_uint8;
      if (bits <= 16) return sign_ext ? &ffi_type_sint16 : &ffi_type_uint16;
      if (bits <= 32) return sign_ext ? &ffi_type_sint32 : &ffi_type_uint32;
      if (bits <= 64) return sign_ext ? &ffi_type_sint64 : &ffi_type_uint64;
      if (bits == 128) {
        // x86_64 SysV ABI: __int128 matches struct { uint64_t lo, hi; } (two GPRs / rax:rdx).
        const std::string key = "__i128";
        auto it = type_cache.find(key);
        if (it != type_cache.end()) return &it->second->type;
        auto owned = std::make_unique<OwnedFFIType>();
        owned->elements = {&ffi_type_uint64, &ffi_type_uint64, nullptr};
        owned->type.type = FFI_TYPE_STRUCT;
        owned->type.elements = owned->elements.data();
        ffi_type* ptr = &owned->type;
        type_cache.emplace(key, std::move(owned));
        return ptr;
      }
      return makeByteArrayStructLocked((bits + 7u) / 8u);
    }
    if (ty->isFloatTy()) return &ffi_type_float;
    if (ty->isDoubleTy()) return &ffi_type_double;
    if (ty->isX86_FP80Ty()) return &ffi_type_longdouble;
    if (ty->isHalfTy() || ty->isBFloatTy()) return &ffi_type_uint16;
    if (ty->isFP128Ty()) {
      const std::string key = "__fp128";
      auto it = type_cache.find(key);
      if (it != type_cache.end()) return &it->second->type;
      auto owned = std::make_unique<OwnedFFIType>();
      owned->elements = {&ffi_type_double, &ffi_type_double, nullptr};
      owned->type.type = FFI_TYPE_STRUCT;
      owned->type.elements = owned->elements.data();
      ffi_type* ptr = &owned->type;
      type_cache.emplace(key, std::move(owned));
      return ptr;
    }
    if (ty->isPointerTy()) return &ffi_type_pointer;

    std::string key = buildTypeKey(ty, dl, sign_ext);
    if (auto it = type_cache.find(key); it != type_cache.end()) {
      return &it->second->type;
    }

    if (const auto* vt = llvm::dyn_cast<llvm::FixedVectorType>(ty)) {
      const uint64_t n = vt->getNumElements();
      llvm::Type* et = vt->getElementType();
      const uint64_t elem_bits = dl.getTypeSizeInBits(et).getFixedValue();
      if (elem_bits % 8u != 0) {
        size_t sz = static_cast<size_t>(
            dl.getTypeStoreSize(const_cast<llvm::FixedVectorType*>(vt)).getFixedValue());
        return makeByteArrayStructLocked(sz);
      }
      // <2 x float> -> struct { float, float } -> x86_64 SysV single SSE eightbyte (xmm0)!
      auto owned = std::make_unique<OwnedFFIType>();
      ffi_type* elem_ft = getOrBuildFFITypeLocked(et, dl, false);
      owned->elements.assign(static_cast<size_t>(n) + 1, elem_ft);
      owned->elements.back() = nullptr;
      owned->type.type = FFI_TYPE_STRUCT;
      owned->type.elements = owned->elements.data();
      ffi_type* ptr = &owned->type;
      type_cache.emplace(std::move(key), std::move(owned));
      return ptr;
    }

    if (const auto* at = llvm::dyn_cast<llvm::ArrayType>(ty)) {
      const size_t alloc_sz = static_cast<size_t>(
          dl.getTypeAllocSize(const_cast<llvm::ArrayType*>(at)).getFixedValue());
      if (alloc_sz == 0) return &ffi_type_void;
      auto owned = std::make_unique<OwnedFFIType>();
      appendFlattenedElementsLocked(at, dl, owned->elements);
      if (owned->elements.empty()) return makeByteArrayStructLocked(alloc_sz);
      owned->elements.push_back(nullptr);
      owned->type.type = FFI_TYPE_STRUCT;
      owned->type.elements = owned->elements.data();
      ffi_type* ptr = &owned->type;
      type_cache.emplace(std::move(key), std::move(owned));
      return ptr;
    }

    if (const auto* st = llvm::dyn_cast<llvm::StructType>(ty)) {
      const llvm::StructLayout* sl =
          dl.getStructLayout(const_cast<llvm::StructType*>(st));
      const size_t alloc_sz = static_cast<size_t>(sl->getSizeInBytes());
      if (alloc_sz == 0) return &ffi_type_void;

      if (st->isPacked()) {
        // Verify whether any field is unaligned relative to natural ABI alignment;
        // if so, fall back to exact byte-struct so libffi matches DataLayout size/offsets.
        bool has_unaligned = false;
        for (unsigned i = 0; i < st->getNumElements(); ++i) {
          llvm::Type* ft = st->getElementType(i);
          uint64_t off = sl->getElementOffset(i);
          uint64_t abi_align = dl.getABITypeAlign(ft).value();
          if (abi_align > 1 && (off % abi_align) != 0) {
            has_unaligned = true;
            break;
          }
        }
        if (has_unaligned) {
          return makeByteArrayStructLocked(alloc_sz);
        }
      }

      auto owned = std::make_unique<OwnedFFIType>();
      for (unsigned i = 0; i < st->getNumElements(); ++i) {
        appendFlattenedElementsLocked(st->getElementType(i), dl, owned->elements);
      }
      if (owned->elements.empty()) {
        return makeByteArrayStructLocked(alloc_sz);
      }
      owned->elements.push_back(nullptr);
      owned->type.type = FFI_TYPE_STRUCT;
      owned->type.elements = owned->elements.data();

      // Verify libffi's computed struct size matches LLVM DataLayout exactly.
      std::vector<size_t> offsets(owned->elements.size() - 1, 0);
      if (ffi_get_struct_offsets(FFI_DEFAULT_ABI, &owned->type, offsets.data()) != FFI_OK ||
          owned->type.size != alloc_sz) {
        return makeByteArrayStructLocked(alloc_sz);
      }

      ffi_type* ptr = &owned->type;
      type_cache.emplace(std::move(key), std::move(owned));
      return ptr;
    }

    const size_t sz = static_cast<size_t>(
        dl.getTypeAllocSize(const_cast<llvm::Type*>(ty)).getFixedValue());
    return makeByteArrayStructLocked(sz);
  }

  // Builds a CachedCif or retrieves it from cache.
  Result<CachedCif*> getOrBuildCif(const std::string& cif_key,
                                   bool is_vararg,
                                   unsigned nfixed_ffi,
                                   ffi_type* ret_ft,
                                   std::vector<ffi_type*> arg_fts) {
    std::lock_guard<std::mutex> lock(mu);
    if (auto it = cif_cache.find(cif_key); it != cif_cache.end()) {
      return it->second.get();
    }
    auto entry = std::make_unique<CachedCif>();
    entry->ret_type = ret_ft;
    entry->arg_types = std::move(arg_fts);

    ffi_status st = FFI_OK;
    if (is_vararg) {
      st = ffi_prep_cif_var(&entry->cif,
                            FFI_DEFAULT_ABI,
                            nfixed_ffi,
                            static_cast<unsigned>(entry->arg_types.size()),
                            entry->ret_type,
                            entry->arg_types.empty() ? nullptr : entry->arg_types.data());
    } else {
      st = ffi_prep_cif(&entry->cif,
                        FFI_DEFAULT_ABI,
                        static_cast<unsigned>(entry->arg_types.size()),
                        entry->ret_type,
                        entry->arg_types.empty() ? nullptr : entry->arg_types.data());
    }
    if (st != FFI_OK) {
      return Error::make(ErrorCode::InterpError,
                         "libffi ffi_prep_cif failed for signature: " + cif_key);
    }
    CachedCif* raw = entry.get();
    cif_cache.emplace(cif_key, std::move(entry));
    return raw;
  }

  Result<InterpValue> callNativeInternal(void* fn_ptr,
                                         const llvm::FunctionType* fn_type,
                                         const std::vector<const llvm::Type*>& actual_arg_types,
                                         const std::vector<FFIParamAttr>& param_attrs,
                                         bool ret_sign_ext,
                                         const llvm::DataLayout& dl,
                                         const std::vector<InterpValue>& args) {
    if (!fn_ptr) {
      return Error::make(ErrorCode::InterpError, "FFIBridge::callNative: null function pointer");
    }
    if (!fn_type) {
      return Error::make(ErrorCode::InvalidArgument, "FFIBridge::callNative: null FunctionType");
    }

    const unsigned nfixed = fn_type->getNumParams();
    if (!fn_type->isVarArg() && args.size() != nfixed) {
      return Error::make(ErrorCode::InvalidArgument,
                         "FFIBridge::callNative: expected " + std::to_string(nfixed) +
                             " args, got " + std::to_string(args.size()));
    }
    if (fn_type->isVarArg() && args.size() < nfixed) {
      return Error::make(ErrorCode::InvalidArgument,
                         "FFIBridge::callNative: variadic call expects at least " +
                             std::to_string(nfixed) + " args, got " +
                             std::to_string(args.size()));
    }

    llvm::Type* ret_ty = fn_type->getReturnType();
    std::ostringstream key_oss;
    key_oss << (fn_type->isVarArg() ? "V:" : "F:");

    ffi_type* ret_ft = nullptr;
    std::vector<ffi_type*> arg_fts;
    std::vector<int> llvm_to_ffi(args.size(), -1);
    unsigned nfixed_ffi = 0;

    {
      std::lock_guard<std::mutex> lock(mu);
      ret_ft = getOrBuildFFITypeLocked(ret_ty, dl, ret_sign_ext);
      key_oss << buildTypeKey(ret_ty, dl, ret_sign_ext) << "(";

      for (size_t i = 0; i < args.size(); ++i) {
        if (i == nfixed) {
          nfixed_ffi = static_cast<unsigned>(arg_fts.size());
          key_oss << "...";
        }
        FFIParamAttr attr = (i < param_attrs.size()) ? param_attrs[i] : FFIParamAttr{};
        const llvm::Type* arg_ty = nullptr;
        if (i < actual_arg_types.size() && actual_arg_types[i]) {
          arg_ty = actual_arg_types[i];
        } else if (i < nfixed) {
          arg_ty = fn_type->getParamType(static_cast<unsigned>(i));
        }

        if (i > 0) key_oss << ",";
        ffi_type* ft = nullptr;
        if (attr.byval_type) {
          ft = getOrBuildFFITypeLocked(attr.byval_type, dl, false);
          key_oss << "byval(" << buildTypeKey(attr.byval_type, dl, false) << ")";
        } else if (arg_ty) {
          ft = getOrBuildFFITypeLocked(arg_ty, dl, attr.sign_ext);
          key_oss << buildTypeKey(arg_ty, dl, attr.sign_ext);
        } else {
          // Infer variadic argument type from InterpValue (C default argument promotions).
          switch (args[i].tag) {
            case InterpValue::Tag::Void:
              ft = &ffi_type_void;
              key_oss << "void";
              break;
            case InterpValue::Tag::Int:
              if (args[i].bit_width <= 32) {
                ft = &ffi_type_sint32;
                key_oss << "vs32";
              } else if (args[i].bit_width <= 64) {
                ft = &ffi_type_uint64;
                key_oss << "vu64";
              } else {
                ft = makeByteArrayStructLocked((args[i].bit_width + 7u) / 8u);
                key_oss << "vi" << args[i].bit_width;
              }
              break;
            case InterpValue::Tag::Float:
              // C variadic default promotion: float -> double
              ft = &ffi_type_double;
              key_oss << "vf64";
              break;
            case InterpValue::Tag::Double:
              ft = &ffi_type_double;
              key_oss << "vf64";
              break;
            case InterpValue::Tag::Pointer:
              ft = &ffi_type_pointer;
              key_oss << "ptr";
              break;
            case InterpValue::Tag::Aggregate:
              ft = makeByteArrayStructLocked(args[i].bytes.size());
              key_oss << "vagg" << args[i].bytes.size();
              break;
          }
        }

        if (ft == &ffi_type_void) {
          // Empty struct parameter: omitted in SysV ABI.
          continue;
        }
        llvm_to_ffi[i] = static_cast<int>(arg_fts.size());
        arg_fts.push_back(ft);
      }
      if (!fn_type->isVarArg() || args.size() == nfixed) {
        nfixed_ffi = static_cast<unsigned>(arg_fts.size());
      }
      key_oss << ")";
    }

    auto cif_res = getOrBuildCif(
        key_oss.str(), fn_type->isVarArg(), nfixed_ffi, ret_ft, arg_fts);
    if (!cif_res.ok()) return cif_res.error();
    CachedCif* cached = cif_res.value();

    // Marshal argument values into stable storage buffers.
    const size_t n_ffi_args = cached->arg_types.size();
    std::vector<void*> avalues(n_ffi_args, nullptr);
    std::vector<uint64_t> scalar_slots(args.size(), 0);
    std::vector<double> double_slots(args.size(), 0.0);
    std::vector<float> float_slots(args.size(), 0.0f);
    std::vector<void*> ptr_slots(args.size(), nullptr);
    std::vector<std::vector<uint8_t>> agg_buffers(args.size());

    for (size_t i = 0; i < args.size(); ++i) {
      const int ffi_idx = llvm_to_ffi[i];
      if (ffi_idx < 0) continue;

      FFIParamAttr attr = (i < param_attrs.size()) ? param_attrs[i] : FFIParamAttr{};
      if (attr.byval_type) {
        if (!args[i].ptr) {
          return Error::make(ErrorCode::InterpError,
                             "Null pointer passed for byval argument " + std::to_string(i));
        }
        // Pass pointer directly to the struct memory; libffi copies it by value onto the stack.
        avalues[ffi_idx] = args[i].ptr;
        continue;
      }

      const llvm::Type* arg_ty = nullptr;
      if (i < actual_arg_types.size() && actual_arg_types[i]) {
        arg_ty = actual_arg_types[i];
      } else if (i < nfixed) {
        arg_ty = fn_type->getParamType(static_cast<unsigned>(i));
      }

      if (arg_ty) {
        if (arg_ty->isPointerTy()) {
          ptr_slots[i] = args[i].ptr;
          avalues[ffi_idx] = &ptr_slots[i];
        } else if (arg_ty->isFloatTy()) {
          float_slots[i] = args[i].f32;
          avalues[ffi_idx] = &float_slots[i];
        } else if (arg_ty->isDoubleTy()) {
          double_slots[i] = args[i].f64;
          avalues[ffi_idx] = &double_slots[i];
        } else if (arg_ty->isIntegerTy() && arg_ty->getIntegerBitWidth() <= 64) {
          if (attr.sign_ext) {
            int64_t sv = args[i].asS64();
            std::memcpy(&scalar_slots[i], &sv, sizeof(sv));
          } else {
            scalar_slots[i] = args[i].asU64();
          }
          avalues[ffi_idx] = &scalar_slots[i];
        } else {
          // Struct, Array, Vector, i128, half, x86_fp80, fp128
          agg_buffers[i] = valueToRawBytes(args[i], arg_ty, dl);
          size_t needed = std::max<size_t>(agg_buffers[i].size(), cached->arg_types[ffi_idx]->size);
          if (agg_buffers[i].size() < needed) {
            agg_buffers[i].resize(needed, 0);
          }
          avalues[ffi_idx] = agg_buffers[i].data();
        }
      } else {
        // Inferred variadic argument
        switch (args[i].tag) {
          case InterpValue::Tag::Int:
            if (args[i].bit_width <= 32) {
              int32_t sv = static_cast<int32_t>(args[i].asS64());
              std::memcpy(&scalar_slots[i], &sv, sizeof(sv));
              avalues[ffi_idx] = &scalar_slots[i];
            } else if (args[i].bit_width <= 64) {
              scalar_slots[i] = args[i].asU64();
              avalues[ffi_idx] = &scalar_slots[i];
            } else {
              agg_buffers[i] = args[i].bytes;
              agg_buffers[i].resize(
                  std::max<size_t>(agg_buffers[i].size(), cached->arg_types[ffi_idx]->size), 0);
              avalues[ffi_idx] = agg_buffers[i].data();
            }
            break;
          case InterpValue::Tag::Float:
            double_slots[i] = static_cast<double>(args[i].f32);
            avalues[ffi_idx] = &double_slots[i];
            break;
          case InterpValue::Tag::Double:
            double_slots[i] = args[i].f64;
            avalues[ffi_idx] = &double_slots[i];
            break;
          case InterpValue::Tag::Pointer:
            ptr_slots[i] = args[i].ptr;
            avalues[ffi_idx] = &ptr_slots[i];
            break;
          case InterpValue::Tag::Aggregate:
            agg_buffers[i] = args[i].bytes;
            agg_buffers[i].resize(
                std::max<size_t>(agg_buffers[i].size(), cached->arg_types[ffi_idx]->size), 0);
            avalues[ffi_idx] = agg_buffers[i].data();
            break;
          case InterpValue::Tag::Void:
            break;
        }
      }
    }

    // Allocate aligned return buffer of at least sizeof(ffi_arg) to satisfy libffi invariant.
    const size_t ret_alloc_sz =
        ret_ty->isVoidTy()
            ? 0
            : static_cast<size_t>(dl.getTypeAllocSize(ret_ty).getFixedValue());
    const size_t ret_buf_sz =
        std::max<size_t>({sizeof(ffi_arg), cached->ret_type->size, ret_alloc_sz, 16u});
    AlignedBuf ret_buf = allocAligned(ret_buf_sz, 16);
    if (!ret_buf) {
      return Error::make(ErrorCode::InternalError, "Failed to allocate FFI return buffer");
    }

    ffi_call(&cached->cif,
             FFI_FN(fn_ptr),
             ret_ft == &ffi_type_void ? nullptr : ret_buf.get(),
             avalues.empty() ? nullptr : avalues.data());

    if (ret_ty->isVoidTy()) {
      return InterpValue::makeVoid();
    }
    if (ret_alloc_sz == 0) {
      return InterpValue::makeAggregate({});
    }
    if (ret_ty->isIntegerTy() && ret_ty->getIntegerBitWidth() <= 64) {
      ffi_arg raw = 0;
      std::memcpy(&raw, ret_buf.get(), sizeof(raw));
      return InterpValue::makeInt(static_cast<uint64_t>(raw), ret_ty->getIntegerBitWidth());
    }
    return rawBytesToValue(ret_ty, ret_buf.get(), ret_buf_sz, dl);
  }

  Result<void*> createClosureInternal(const llvm::FunctionType* fn_type,
                                      const std::vector<FFIParamAttr>& param_attrs,
                                      bool ret_sign_ext,
                                      const llvm::DataLayout& dl,
                                      InterpretedInvokeFn callback) {
    if (!fn_type) {
      return Error::make(ErrorCode::InvalidArgument, "FFIBridge::createClosure: null FunctionType");
    }
    auto rec = std::make_unique<ClosureRecord>();
    rec->callback = std::move(callback);

    llvm::Type* ret_ty = fn_type->getReturnType();
    FFIParamAttr ret_attr;
    ret_attr.sign_ext = ret_sign_ext;
    rec->ret_desc = describeType(ret_ty, dl, ret_attr);

    const unsigned nparams = fn_type->getNumParams();
    rec->param_descs.reserve(nparams);
    rec->llvm_to_ffi_param.assign(nparams, -1);

    {
      std::lock_guard<std::mutex> lock(mu);
      for (unsigned i = 0; i < nparams; ++i) {
        FFIParamAttr attr = (i < param_attrs.size()) ? param_attrs[i] : FFIParamAttr{};
        llvm::Type* pty = fn_type->getParamType(i);
        ValueDesc pd = describeType(pty, dl, attr);
        if (pd.is_sret) {
          rec->sret_llvm_idx = static_cast<int>(i);
        }
        rec->param_descs.push_back(pd);
        if (pd.is_empty_aggregate) {
          continue;
        }
        ffi_type* ft = attr.byval_type
                           ? getOrBuildFFITypeLocked(attr.byval_type, dl, false)
                           : getOrBuildFFITypeLocked(pty, dl, attr.sign_ext);
        if (ft == &ffi_type_void) {
          continue;
        }
        int ffi_idx = static_cast<int>(rec->arg_ffi_types.size());
        rec->llvm_to_ffi_param[i] = ffi_idx;
        if (pd.is_sret) {
          rec->sret_ffi_idx = ffi_idx;
        }
        rec->arg_ffi_types.push_back(ft);
      }

      if (rec->sret_llvm_idx >= 0) {
        // x86_64 SysV ABI: functions returning via sret MUST return the sret pointer in %rax.
        rec->ret_ffi_type = &ffi_type_pointer;
      } else {
        rec->ret_ffi_type = getOrBuildFFITypeLocked(ret_ty, dl, ret_sign_ext);
      }
    }

    ffi_status st = ffi_prep_cif(
        &rec->cif,
        FFI_DEFAULT_ABI,
        static_cast<unsigned>(rec->arg_ffi_types.size()),
        rec->ret_ffi_type,
        rec->arg_ffi_types.empty() ? nullptr : rec->arg_ffi_types.data());
    if (st != FFI_OK) {
      return Error::make(ErrorCode::InterpError,
                         "FFIBridge::createClosure: ffi_prep_cif failed");
    }

    void* code_ptr = nullptr;
    auto* closure = static_cast<ffi_closure*>(ffi_closure_alloc(sizeof(ffi_closure), &code_ptr));
    if (!closure || !code_ptr) {
      return Error::make(ErrorCode::InternalError,
                         "FFIBridge::createClosure: ffi_closure_alloc failed");
    }

    st = ffi_prep_closure_loc(closure, &rec->cif, &closureTrampoline, rec.get(), code_ptr);
    if (st != FFI_OK) {
      ffi_closure_free(closure);
      return Error::make(ErrorCode::InterpError,
                         "FFIBridge::createClosure: ffi_prep_closure_loc failed");
    }

    rec->closure = closure;
    rec->code_ptr = code_ptr;
    {
      std::lock_guard<std::mutex> lock(mu);
      closures.emplace(code_ptr, std::move(rec));
    }
    return code_ptr;
  }
};

FFIBridge::FFIBridge() : impl_(std::make_unique<Impl>()) {}
FFIBridge::~FFIBridge() = default;

Result<InterpValue> FFIBridge::callNative(void* fn_ptr,
                                          const llvm::FunctionType* fn_type,
                                          const llvm::DataLayout& dl,
                                          const std::vector<InterpValue>& args) {
  return impl_->callNativeInternal(fn_ptr, fn_type, {}, {}, false, dl, args);
}

Result<InterpValue> FFIBridge::callNative(void* fn_ptr,
                                          const llvm::CallBase* call_site,
                                          const llvm::DataLayout& dl,
                                          const std::vector<InterpValue>& args) {
  if (!call_site) {
    return Error::make(ErrorCode::InvalidArgument, "FFIBridge::callNative: null CallBase");
  }
  const llvm::FunctionType* fn_type = call_site->getFunctionType();
  const unsigned nargs = call_site->arg_size();
  std::vector<const llvm::Type*> actual_types(nargs, nullptr);
  std::vector<FFIParamAttr> attrs(nargs);

  for (unsigned i = 0; i < nargs; ++i) {
    actual_types[i] = call_site->getArgOperand(i)->getType();
    if (auto* bv = call_site->getParamByValType(i)) {
      attrs[i].byval_type = bv;
      if (auto al = call_site->getParamAlign(i)) {
        attrs[i].byval_align = static_cast<uint32_t>(al->value());
      }
    }
    if (auto* sr = call_site->getParamStructRetType(i)) {
      attrs[i].sret_type = sr;
    }
    attrs[i].sign_ext = call_site->paramHasAttr(i, llvm::Attribute::SExt);
    attrs[i].zero_ext = call_site->paramHasAttr(i, llvm::Attribute::ZExt);
  }
  const bool ret_sext = call_site->hasRetAttr(llvm::Attribute::SExt);
  return impl_->callNativeInternal(fn_ptr, fn_type, actual_types, attrs, ret_sext, dl, args);
}

Result<InterpValue> FFIBridge::callNative(void* fn_ptr,
                                          const llvm::Function* fn,
                                          const llvm::DataLayout& dl,
                                          const std::vector<InterpValue>& args) {
  if (!fn) {
    return Error::make(ErrorCode::InvalidArgument, "FFIBridge::callNative: null Function");
  }
  const llvm::FunctionType* fn_type = fn->getFunctionType();
  const unsigned nparams = fn_type->getNumParams();
  std::vector<FFIParamAttr> attrs(nparams);
  for (unsigned i = 0; i < nparams; ++i) {
    if (auto* bv = fn->getParamByValType(i)) {
      attrs[i].byval_type = bv;
      if (auto al = fn->getParamAlign(i)) {
        attrs[i].byval_align = static_cast<uint32_t>(al->value());
      }
    }
    if (auto* sr = fn->getParamStructRetType(i)) {
      attrs[i].sret_type = sr;
    }
    attrs[i].sign_ext = fn->hasParamAttribute(i, llvm::Attribute::SExt);
    attrs[i].zero_ext = fn->hasParamAttribute(i, llvm::Attribute::ZExt);
  }
  const bool ret_sext = fn->hasRetAttribute(llvm::Attribute::SExt);
  return impl_->callNativeInternal(fn_ptr, fn_type, {}, attrs, ret_sext, dl, args);
}

Result<void*> FFIBridge::createClosure(const llvm::FunctionType* fn_type,
                                       const llvm::DataLayout& dl,
                                       InterpretedInvokeFn callback) {
  return impl_->createClosureInternal(fn_type, {}, false, dl, std::move(callback));
}

Result<void*> FFIBridge::createClosure(const llvm::Function* fn,
                                       const llvm::DataLayout& dl,
                                       InterpretedInvokeFn callback) {
  if (!fn) {
    return Error::make(ErrorCode::InvalidArgument, "FFIBridge::createClosure: null Function");
  }
  const llvm::FunctionType* fn_type = fn->getFunctionType();
  const unsigned nparams = fn_type->getNumParams();
  std::vector<FFIParamAttr> attrs(nparams);
  for (unsigned i = 0; i < nparams; ++i) {
    if (auto* bv = fn->getParamByValType(i)) {
      attrs[i].byval_type = bv;
      if (auto al = fn->getParamAlign(i)) {
        attrs[i].byval_align = static_cast<uint32_t>(al->value());
      }
    }
    if (auto* sr = fn->getParamStructRetType(i)) {
      attrs[i].sret_type = sr;
    }
    attrs[i].sign_ext = fn->hasParamAttribute(i, llvm::Attribute::SExt);
    attrs[i].zero_ext = fn->hasParamAttribute(i, llvm::Attribute::ZExt);
  }
  const bool ret_sext = fn->hasRetAttribute(llvm::Attribute::SExt);
  return impl_->createClosureInternal(fn_type, attrs, ret_sext, dl, std::move(callback));
}

void FFIBridge::destroyClosure(void* closure_code_ptr) {
  if (!closure_code_ptr) return;
  std::unique_ptr<ClosureRecord> doomed;
  {
    std::lock_guard<std::mutex> lock(impl_->mu);
    auto it = impl_->closures.find(closure_code_ptr);
    if (it == impl_->closures.end()) return;
    doomed = std::move(it->second);
    impl_->closures.erase(it);
  }
  if (doomed && doomed->closure) {
    ffi_closure_free(doomed->closure);
    doomed->closure = nullptr;
  }
}

}  // namespace llvmvm::interp
