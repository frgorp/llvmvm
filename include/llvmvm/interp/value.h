#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace llvm {
class APFloat;
class APInt;
class DataLayout;
class FixedVectorType;
class Type;
}  // namespace llvm

namespace llvmvm::interp {

// Generic runtime value representation for the LLVM 23 Tier 0 IR Interpreter.
// Handles opaque pointers, arbitrary-width integers (1..128+ bits), floats/doubles/half/fp128,
// and aggregate/vector payloads stored as raw little-endian byte buffers matching DataLayout.
struct InterpValue {
  enum class Tag : uint8_t {
    Void = 0,
    Int,      // Up to 64-bit fast path in `u64`; >64-bit in `bytes` (with `bit_width`)
    Float,
    Double,
    Pointer,
    Aggregate,  // Struct, Array, Vector, half/bfloat/fp80/fp128 in DataLayout byte layout
  };

  Tag tag = Tag::Void;
  uint32_t bit_width = 0;
  union {
    uint64_t u64;
    int64_t i64;
    float f32;
    double f64;
    void* ptr;
  };
  std::vector<uint8_t> bytes;

  InterpValue() : u64(0) {}

  static InterpValue makeVoid() { return InterpValue{}; }

  static InterpValue makeInt(uint64_t v, uint32_t bits) {
    InterpValue iv;
    iv.tag = Tag::Int;
    iv.bit_width = bits;
    if (bits == 0) {
      iv.u64 = 0;
    } else if (bits < 64) {
      iv.u64 = v & ((1ULL << bits) - 1ULL);
    } else if (bits == 64) {
      iv.u64 = v;
    } else {
      iv.u64 = v;
      size_t nbytes = (bits + 7u) / 8u;
      iv.bytes.assign(nbytes, 0);
      std::memcpy(iv.bytes.data(), &v, sizeof(v));
    }
    return iv;
  }

  static InterpValue makeAPInt(const llvm::APInt& ap);
  static InterpValue makeAPFloat(const llvm::APFloat& ap, const llvm::Type* ty);
  static InterpValue makeZero(const llvm::Type* ty, const llvm::DataLayout& dl);

  static InterpValue makeFloat(float v) {
    InterpValue iv;
    iv.tag = Tag::Float;
    iv.bit_width = 32;
    iv.f32 = v;
    return iv;
  }

  static InterpValue makeDouble(double v) {
    InterpValue iv;
    iv.tag = Tag::Double;
    iv.bit_width = 64;
    iv.f64 = v;
    return iv;
  }

  static InterpValue makePointer(void* p) {
    InterpValue iv;
    iv.tag = Tag::Pointer;
    iv.bit_width = 64;
    iv.ptr = p;
    return iv;
  }

  static InterpValue makeAggregate(std::vector<uint8_t> raw) {
    InterpValue iv;
    iv.tag = Tag::Aggregate;
    iv.bit_width = static_cast<uint32_t>(raw.size() * 8);
    iv.bytes = std::move(raw);
    return iv;
  }

  uint64_t asU64() const;
  int64_t asS64() const;
  bool asBool() const { return (asU64() & 1ULL) != 0; }
  llvm::APInt toAPInt(uint32_t target_bits = 0) const;
  llvm::APFloat toAPFloat(const llvm::Type* ty) const;
  std::string toString(const llvm::Type* ty = nullptr) const;
};

// Memory serialization/deserialization honoring LLVM DataLayout.
void storeValueToMemory(const InterpValue& val,
                        const llvm::Type* ty,
                        void* dst,
                        const llvm::DataLayout& dl);

InterpValue loadValueFromMemory(const llvm::Type* ty,
                                const void* src,
                                const llvm::DataLayout& dl);

std::vector<uint8_t> valueToRawBytes(const InterpValue& val,
                                     const llvm::Type* ty,
                                     const llvm::DataLayout& dl);

InterpValue rawBytesToValue(const llvm::Type* ty,
                            const uint8_t* data,
                            size_t len,
                            const llvm::DataLayout& dl);

// Fixed-width vector element access (supports both byte-aligned and bit-packed <N x i1> vectors).
InterpValue extractVectorElement(const InterpValue& vec,
                                 const llvm::FixedVectorType* vec_ty,
                                 uint64_t idx,
                                 const llvm::DataLayout& dl);

InterpValue insertVectorElement(const InterpValue& vec,
                                const InterpValue& elem,
                                const llvm::FixedVectorType* vec_ty,
                                uint64_t idx,
                                const llvm::DataLayout& dl);

// Aggregate (struct/array) nested value access.
InterpValue extractAggregateValue(const InterpValue& agg,
                                  const llvm::Type* agg_ty,
                                  const std::vector<unsigned>& indices,
                                  const llvm::DataLayout& dl);

InterpValue insertAggregateValue(const InterpValue& agg,
                                 const InterpValue& elem,
                                 const llvm::Type* agg_ty,
                                 const std::vector<unsigned>& indices,
                                 const llvm::DataLayout& dl);

// Bit-preserving cast between equal-bitwidth LLVM types.
InterpValue bitcastValue(const InterpValue& src,
                         const llvm::Type* src_ty,
                         const llvm::Type* dst_ty,
                         const llvm::DataLayout& dl);

}  // namespace llvmvm::interp
