#include "llvmvm/interp/value.h"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <sstream>

#include <llvm/ADT/APFloat.h>
#include <llvm/ADT/APInt.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Type.h>

namespace llvmvm::interp {

namespace {

inline size_t typeStoreBytes(const llvm::Type* ty, const llvm::DataLayout& dl) {
  if (!ty || ty->isVoidTy()) return 0;
  return static_cast<size_t>(
      dl.getTypeStoreSize(const_cast<llvm::Type*>(ty)).getFixedValue());
}

inline size_t typeAllocBytes(const llvm::Type* ty, const llvm::DataLayout& dl) {
  if (!ty || ty->isVoidTy()) return 0;
  return static_cast<size_t>(
      dl.getTypeAllocSize(const_cast<llvm::Type*>(ty)).getFixedValue());
}

inline uint64_t typeSizeBits(const llvm::Type* ty, const llvm::DataLayout& dl) {
  if (!ty || ty->isVoidTy()) return 0;
  return dl.getTypeSizeInBits(const_cast<llvm::Type*>(ty)).getFixedValue();
}

void writeAPIntLE(const llvm::APInt& ap, uint8_t* dst, size_t nbytes) {
  std::memset(dst, 0, nbytes);
  const unsigned num_words = ap.getNumWords();
  const uint64_t* raw = ap.getRawData();
  const size_t copy_bytes =
      std::min<size_t>(nbytes, static_cast<size_t>(num_words) * sizeof(uint64_t));
  if (copy_bytes > 0) {
    std::memcpy(dst, raw, copy_bytes);
  }
}

llvm::APInt readAPIntLE(const uint8_t* src, size_t nbytes, unsigned bits) {
  if (bits == 0) return llvm::APInt(1, 0);
  const unsigned num_words = (bits + 63u) / 64u;
  std::vector<uint64_t> words(num_words, 0);
  const size_t copy_bytes =
      std::min<size_t>(nbytes, static_cast<size_t>(num_words) * sizeof(uint64_t));
  if (copy_bytes > 0 && src) {
    std::memcpy(words.data(), src, copy_bytes);
  }
  return llvm::APInt(bits, words);
}

void maskTopBits(std::vector<uint8_t>& buf, uint32_t bits) {
  if (buf.empty()) return;
  uint32_t rem = bits % 8u;
  if (rem != 0) {
    buf.back() &= static_cast<uint8_t>((1u << rem) - 1u);
  }
}

}  // namespace

InterpValue InterpValue::makeAPInt(const llvm::APInt& ap) {
  const unsigned bits = ap.getBitWidth();
  if (bits <= 64) {
    return makeInt(ap.getZExtValue(), bits);
  }
  InterpValue iv;
  iv.tag = Tag::Int;
  iv.bit_width = bits;
  const size_t nbytes = (bits + 7u) / 8u;
  iv.bytes.resize(nbytes, 0);
  writeAPIntLE(ap, iv.bytes.data(), nbytes);
  maskTopBits(iv.bytes, bits);
  iv.u64 = ap.getRawData()[0];
  return iv;
}

InterpValue InterpValue::makeAPFloat(const llvm::APFloat& ap, const llvm::Type* ty) {
  if (ty->isFloatTy()) {
    return makeFloat(ap.convertToFloat());
  }
  if (ty->isDoubleTy()) {
    return makeDouble(ap.convertToDouble());
  }
  llvm::APInt bits = ap.bitcastToAPInt();
  const size_t nbytes = (bits.getBitWidth() + 7u) / 8u;
  std::vector<uint8_t> raw(nbytes, 0);
  writeAPIntLE(bits, raw.data(), nbytes);
  InterpValue iv = makeAggregate(std::move(raw));
  iv.bit_width = bits.getBitWidth();
  return iv;
}

InterpValue InterpValue::makeZero(const llvm::Type* ty, const llvm::DataLayout& dl) {
  if (!ty || ty->isVoidTy()) return makeVoid();
  if (ty->isIntegerTy()) {
    const uint32_t bits = ty->getIntegerBitWidth();
    if (bits <= 64) return makeInt(0, bits);
    InterpValue iv;
    iv.tag = Tag::Int;
    iv.bit_width = bits;
    iv.u64 = 0;
    iv.bytes.assign((bits + 7u) / 8u, 0);
    return iv;
  }
  if (ty->isFloatTy()) return makeFloat(0.0f);
  if (ty->isDoubleTy()) return makeDouble(0.0);
  if (ty->isPointerTy()) return makePointer(nullptr);
  if (ty->isFloatingPointTy()) {
    size_t sz = typeStoreBytes(ty, dl);
    InterpValue iv = makeAggregate(std::vector<uint8_t>(sz, 0));
    iv.bit_width = static_cast<uint32_t>(typeSizeBits(ty, dl));
    return iv;
  }
  // Struct, Array, FixedVector
  size_t sz = ty->isVectorTy() ? typeStoreBytes(ty, dl) : typeAllocBytes(ty, dl);
  return makeAggregate(std::vector<uint8_t>(sz, 0));
}

uint64_t InterpValue::asU64() const {
  switch (tag) {
    case Tag::Void:
      return 0;
    case Tag::Int:
      if (bit_width <= 64) return u64;
      if (bytes.size() >= sizeof(uint64_t)) {
        uint64_t v = 0;
        std::memcpy(&v, bytes.data(), sizeof(v));
        return v;
      }
      return u64;
    case Tag::Pointer:
      return reinterpret_cast<uintptr_t>(ptr);
    case Tag::Float: {
      uint32_t bits = 0;
      std::memcpy(&bits, &f32, sizeof(bits));
      return bits;
    }
    case Tag::Double: {
      uint64_t bits = 0;
      std::memcpy(&bits, &f64, sizeof(bits));
      return bits;
    }
    case Tag::Aggregate: {
      uint64_t v = 0;
      if (!bytes.empty()) {
        std::memcpy(&v, bytes.data(), std::min(bytes.size(), sizeof(v)));
      }
      return v;
    }
  }
  return 0;
}

int64_t InterpValue::asS64() const {
  if (tag == Tag::Int && bit_width > 0 && bit_width < 64) {
    uint64_t shift = 64u - bit_width;
    return static_cast<int64_t>(u64 << shift) >> shift;
  }
  return static_cast<int64_t>(asU64());
}

llvm::APInt InterpValue::toAPInt(uint32_t target_bits) const {
  uint32_t bits = target_bits ? target_bits : (bit_width ? bit_width : 64u);
  if (tag == Tag::Int) {
    if (bit_width <= 64) {
      llvm::APInt ap(std::max<uint32_t>(bit_width, 1u), u64, false);
      return bits == ap.getBitWidth() ? ap : ap.zextOrTrunc(bits);
    }
    llvm::APInt ap = readAPIntLE(bytes.data(), bytes.size(), bit_width);
    return bits == ap.getBitWidth() ? ap : ap.zextOrTrunc(bits);
  }
  if (tag == Tag::Pointer) {
    llvm::APInt ap(64, reinterpret_cast<uintptr_t>(ptr), false);
    return bits == 64 ? ap : ap.zextOrTrunc(bits);
  }
  if (tag == Tag::Float) {
    uint32_t raw = 0;
    std::memcpy(&raw, &f32, sizeof(raw));
    llvm::APInt ap(32, raw, false);
    return bits == 32 ? ap : ap.zextOrTrunc(bits);
  }
  if (tag == Tag::Double) {
    uint64_t raw = 0;
    std::memcpy(&raw, &f64, sizeof(raw));
    llvm::APInt ap(64, raw, false);
    return bits == 64 ? ap : ap.zextOrTrunc(bits);
  }
  if (tag == Tag::Aggregate && !bytes.empty()) {
    return readAPIntLE(bytes.data(), bytes.size(), bits);
  }
  return llvm::APInt(bits, 0);
}

llvm::APFloat InterpValue::toAPFloat(const llvm::Type* ty) const {
  if (ty->isFloatTy()) {
    return llvm::APFloat(f32);
  }
  if (ty->isDoubleTy()) {
    return llvm::APFloat(f64);
  }
  const llvm::fltSemantics& sem = ty->getFltSemantics();
  unsigned bits = llvm::APFloat::semanticsSizeInBits(sem);
  llvm::APInt raw = readAPIntLE(bytes.data(), bytes.size(), bits);
  return llvm::APFloat(sem, raw);
}

std::string InterpValue::toString(const llvm::Type* ty) const {
  char buf[128];
  switch (tag) {
    case Tag::Void:
      return "void";
    case Tag::Int:
      if (bit_width <= 64) {
        std::snprintf(buf, sizeof(buf), "i%u %llu", bit_width,
                      static_cast<unsigned long long>(u64));
        return buf;
      } else {
        llvm::APInt ap = toAPInt(bit_width);
        llvm::SmallString<64> s;
        ap.toString(s, 16, false, true);
        return "i" + std::to_string(bit_width) + " " + std::string(s.str());
      }
    case Tag::Float:
      std::snprintf(buf, sizeof(buf), "float %g", static_cast<double>(f32));
      return buf;
    case Tag::Double:
      std::snprintf(buf, sizeof(buf), "double %g", f64);
      return buf;
    case Tag::Pointer:
      std::snprintf(buf, sizeof(buf), "ptr %p", ptr);
      return buf;
    case Tag::Aggregate: {
      if (ty && ty->isFloatingPointTy()) {
        llvm::APFloat ap = toAPFloat(ty);
        llvm::SmallString<32> s;
        ap.toString(s);
        return "fp(" + std::string(s.str()) + ")";
      }
      std::ostringstream oss;
      oss << "agg[" << bytes.size() << "B]";
      return oss.str();
    }
  }
  return "?";
}

void storeValueToMemory(const InterpValue& val,
                        const llvm::Type* ty,
                        void* dst,
                        const llvm::DataLayout& dl) {
  if (!ty || ty->isVoidTy() || !dst) return;
  const size_t store_sz = typeStoreBytes(ty, dl);
  if (store_sz == 0) return;

  if (ty->isIntegerTy()) {
    const uint32_t bits = ty->getIntegerBitWidth();
    if (bits <= 64) {
      uint64_t v = val.asU64();
      if (bits < 64) v &= (1ULL << bits) - 1ULL;
      std::memcpy(dst, &v, store_sz);
    } else {
      std::memset(dst, 0, store_sz);
      if (!val.bytes.empty()) {
        std::memcpy(dst, val.bytes.data(), std::min(store_sz, val.bytes.size()));
      } else {
        std::memcpy(dst, &val.u64, std::min(store_sz, sizeof(val.u64)));
      }
    }
    return;
  }
  if (ty->isFloatTy()) {
    std::memcpy(dst, &val.f32, sizeof(float));
    return;
  }
  if (ty->isDoubleTy()) {
    std::memcpy(dst, &val.f64, sizeof(double));
    return;
  }
  if (ty->isPointerTy()) {
    std::memcpy(dst, &val.ptr, sizeof(void*));
    return;
  }
  // Half, BFloat, X86_FP80, FP128, Struct, Array, FixedVector
  std::memset(dst, 0, store_sz);
  if (!val.bytes.empty()) {
    std::memcpy(dst, val.bytes.data(), std::min(store_sz, val.bytes.size()));
  }
}

InterpValue loadValueFromMemory(const llvm::Type* ty,
                                const void* src,
                                const llvm::DataLayout& dl) {
  if (!ty || ty->isVoidTy()) return InterpValue::makeVoid();
  const size_t store_sz = typeStoreBytes(ty, dl);

  if (ty->isIntegerTy()) {
    const uint32_t bits = ty->getIntegerBitWidth();
    if (bits <= 64) {
      uint64_t v = 0;
      if (store_sz > 0 && src) {
        std::memcpy(&v, src, std::min(store_sz, sizeof(v)));
      }
      return InterpValue::makeInt(v, bits);
    }
    InterpValue iv;
    iv.tag = InterpValue::Tag::Int;
    iv.bit_width = bits;
    iv.bytes.assign(store_sz, 0);
    if (store_sz > 0 && src) {
      std::memcpy(iv.bytes.data(), src, store_sz);
    }
    maskTopBits(iv.bytes, bits);
    iv.u64 = 0;
    std::memcpy(&iv.u64, iv.bytes.data(), std::min(iv.bytes.size(), sizeof(iv.u64)));
    return iv;
  }
  if (ty->isFloatTy()) {
    float v = 0.0f;
    if (src) std::memcpy(&v, src, sizeof(v));
    return InterpValue::makeFloat(v);
  }
  if (ty->isDoubleTy()) {
    double v = 0.0;
    if (src) std::memcpy(&v, src, sizeof(v));
    return InterpValue::makeDouble(v);
  }
  if (ty->isPointerTy()) {
    void* p = nullptr;
    if (src) std::memcpy(&p, src, sizeof(p));
    return InterpValue::makePointer(p);
  }
  if (ty->isFloatingPointTy()) {
    std::vector<uint8_t> raw(store_sz, 0);
    if (store_sz > 0 && src) {
      std::memcpy(raw.data(), src, store_sz);
    }
    InterpValue iv = InterpValue::makeAggregate(std::move(raw));
    iv.bit_width = static_cast<uint32_t>(typeSizeBits(ty, dl));
    return iv;
  }
  // Struct, Array, FixedVector
  const size_t buf_sz = ty->isVectorTy() ? store_sz : typeAllocBytes(ty, dl);
  std::vector<uint8_t> raw(buf_sz, 0);
  if (store_sz > 0 && src) {
    std::memcpy(raw.data(), src, std::min(buf_sz, store_sz));
  }
  return InterpValue::makeAggregate(std::move(raw));
}

std::vector<uint8_t> valueToRawBytes(const InterpValue& val,
                                     const llvm::Type* ty,
                                     const llvm::DataLayout& dl) {
  const size_t sz =
      (ty && (ty->isStructTy() || ty->isArrayTy())) ? typeAllocBytes(ty, dl)
                                                    : typeStoreBytes(ty, dl);
  std::vector<uint8_t> out(sz, 0);
  if (sz > 0) {
    storeValueToMemory(val, ty, out.data(), dl);
  }
  return out;
}

InterpValue rawBytesToValue(const llvm::Type* ty,
                            const uint8_t* data,
                            size_t len,
                            const llvm::DataLayout& dl) {
  const size_t needed =
      (ty && (ty->isStructTy() || ty->isArrayTy())) ? typeAllocBytes(ty, dl)
                                                    : typeStoreBytes(ty, dl);
  if (len >= needed) {
    return loadValueFromMemory(ty, data, dl);
  }
  std::vector<uint8_t> padded(needed, 0);
  if (len > 0 && data) {
    std::memcpy(padded.data(), data, len);
  }
  return loadValueFromMemory(ty, padded.data(), dl);
}

InterpValue extractVectorElement(const InterpValue& vec,
                                 const llvm::FixedVectorType* vec_ty,
                                 uint64_t idx,
                                 const llvm::DataLayout& dl) {
  llvm::Type* elem_ty = vec_ty->getElementType();
  const uint64_t num_elems = vec_ty->getNumElements();
  if (idx >= num_elems) {
    return InterpValue::makeZero(elem_ty, dl);
  }

  const uint64_t elem_bits = typeSizeBits(elem_ty, dl);
  if (elem_bits % 8u == 0) {
    const size_t stride = typeStoreBytes(elem_ty, dl);
    const size_t offset = static_cast<size_t>(idx) * stride;
    if (offset + stride <= vec.bytes.size()) {
      return loadValueFromMemory(elem_ty, vec.bytes.data() + offset, dl);
    }
    return InterpValue::makeZero(elem_ty, dl);
  }

  // Bit-packed element (e.g., <N x i1>, <N x i4>, ...)
  llvm::APInt result(static_cast<unsigned>(elem_bits), 0);
  const uint64_t start_bit = idx * elem_bits;
  for (uint64_t b = 0; b < elem_bits; ++b) {
    const uint64_t bit_pos = start_bit + b;
    const size_t byte_idx = static_cast<size_t>(bit_pos / 8u);
    const unsigned bit_in_byte = static_cast<unsigned>(bit_pos % 8u);
    if (byte_idx < vec.bytes.size() && ((vec.bytes[byte_idx] >> bit_in_byte) & 1u)) {
      result.setBit(static_cast<unsigned>(b));
    }
  }
  return InterpValue::makeAPInt(result);
}

InterpValue insertVectorElement(const InterpValue& vec,
                                const InterpValue& elem,
                                const llvm::FixedVectorType* vec_ty,
                                uint64_t idx,
                                const llvm::DataLayout& dl) {
  llvm::Type* elem_ty = vec_ty->getElementType();
  const uint64_t num_elems = vec_ty->getNumElements();
  const size_t total_sz = typeStoreBytes(vec_ty, dl);

  InterpValue out = vec;
  out.tag = InterpValue::Tag::Aggregate;
  if (out.bytes.size() < total_sz) {
    out.bytes.resize(total_sz, 0);
  }
  out.bit_width = static_cast<uint32_t>(total_sz * 8u);
  if (idx >= num_elems) {
    return out;
  }

  const uint64_t elem_bits = typeSizeBits(elem_ty, dl);
  if (elem_bits % 8u == 0) {
    const size_t stride = typeStoreBytes(elem_ty, dl);
    const size_t offset = static_cast<size_t>(idx) * stride;
    if (offset + stride <= out.bytes.size()) {
      storeValueToMemory(elem, elem_ty, out.bytes.data() + offset, dl);
    }
    return out;
  }

  // Bit-packed element (e.g., <N x i1>)
  llvm::APInt elem_ap = elem.toAPInt(static_cast<unsigned>(elem_bits));
  const uint64_t start_bit = idx * elem_bits;
  for (uint64_t b = 0; b < elem_bits; ++b) {
    const uint64_t bit_pos = start_bit + b;
    const size_t byte_idx = static_cast<size_t>(bit_pos / 8u);
    const unsigned bit_in_byte = static_cast<unsigned>(bit_pos % 8u);
    if (byte_idx < out.bytes.size()) {
      if (elem_ap[static_cast<unsigned>(b)]) {
        out.bytes[byte_idx] |= static_cast<uint8_t>(1u << bit_in_byte);
      } else {
        out.bytes[byte_idx] &= static_cast<uint8_t>(~(1u << bit_in_byte));
      }
    }
  }
  return out;
}

InterpValue extractAggregateValue(const InterpValue& agg,
                                  const llvm::Type* agg_ty,
                                  const std::vector<unsigned>& indices,
                                  const llvm::DataLayout& dl) {
  const llvm::Type* cur_ty = agg_ty;
  size_t offset = 0;
  for (unsigned idx : indices) {
    if (const auto* st = llvm::dyn_cast<llvm::StructType>(cur_ty)) {
      const llvm::StructLayout* sl = dl.getStructLayout(const_cast<llvm::StructType*>(st));
      offset += static_cast<size_t>(sl->getElementOffset(idx));
      cur_ty = st->getElementType(idx);
    } else if (const auto* at = llvm::dyn_cast<llvm::ArrayType>(cur_ty)) {
      llvm::Type* et = at->getElementType();
      offset += static_cast<size_t>(idx) * typeAllocBytes(et, dl);
      cur_ty = et;
    } else {
      break;
    }
  }
  const size_t elem_sz = typeStoreBytes(cur_ty, dl);
  if (elem_sz == 0) return InterpValue::makeZero(cur_ty, dl);
  if (offset + elem_sz <= agg.bytes.size()) {
    return loadValueFromMemory(cur_ty, agg.bytes.data() + offset, dl);
  }
  return InterpValue::makeZero(cur_ty, dl);
}

InterpValue insertAggregateValue(const InterpValue& agg,
                                 const InterpValue& elem,
                                 const llvm::Type* agg_ty,
                                 const std::vector<unsigned>& indices,
                                 const llvm::DataLayout& dl) {
  const size_t total_sz = typeAllocBytes(agg_ty, dl);
  InterpValue out = agg;
  out.tag = InterpValue::Tag::Aggregate;
  if (out.bytes.size() < total_sz) {
    out.bytes.resize(total_sz, 0);
  }
  out.bit_width = static_cast<uint32_t>(total_sz * 8u);

  const llvm::Type* cur_ty = agg_ty;
  size_t offset = 0;
  for (unsigned idx : indices) {
    if (const auto* st = llvm::dyn_cast<llvm::StructType>(cur_ty)) {
      const llvm::StructLayout* sl = dl.getStructLayout(const_cast<llvm::StructType*>(st));
      offset += static_cast<size_t>(sl->getElementOffset(idx));
      cur_ty = st->getElementType(idx);
    } else if (const auto* at = llvm::dyn_cast<llvm::ArrayType>(cur_ty)) {
      llvm::Type* et = at->getElementType();
      offset += static_cast<size_t>(idx) * typeAllocBytes(et, dl);
      cur_ty = et;
    } else {
      break;
    }
  }
  const size_t elem_sz = typeStoreBytes(cur_ty, dl);
  if (elem_sz > 0 && offset + elem_sz <= out.bytes.size()) {
    storeValueToMemory(elem, cur_ty, out.bytes.data() + offset, dl);
  }
  return out;
}

InterpValue bitcastValue(const InterpValue& src,
                         const llvm::Type* src_ty,
                         const llvm::Type* dst_ty,
                         const llvm::DataLayout& dl) {
  if (src_ty == dst_ty) return src;
  // Fast paths for common scalar bitcasts
  if (src_ty->isPointerTy() && dst_ty->isPointerTy()) {
    return src;
  }
  if (src_ty->isIntegerTy(32) && dst_ty->isFloatTy()) {
    uint32_t bits = static_cast<uint32_t>(src.asU64());
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return InterpValue::makeFloat(f);
  }
  if (src_ty->isFloatTy() && dst_ty->isIntegerTy(32)) {
    uint32_t bits = 0;
    std::memcpy(&bits, &src.f32, sizeof(bits));
    return InterpValue::makeInt(bits, 32);
  }
  if (src_ty->isIntegerTy(64) && dst_ty->isDoubleTy()) {
    uint64_t bits = src.asU64();
    double d = 0.0;
    std::memcpy(&d, &bits, sizeof(d));
    return InterpValue::makeDouble(d);
  }
  if (src_ty->isDoubleTy() && dst_ty->isIntegerTy(64)) {
    uint64_t bits = 0;
    std::memcpy(&bits, &src.f64, sizeof(bits));
    return InterpValue::makeInt(bits, 64);
  }
  std::vector<uint8_t> raw = valueToRawBytes(src, src_ty, dl);
  return rawBytesToValue(dst_ty, raw.data(), raw.size(), dl);
}

}  // namespace llvmvm::interp
