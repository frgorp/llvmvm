#include "llvmvm/core/types.h"

#include <array>
#include <cstring>
#include <cstdlib>
#include <cxxabi.h>

namespace llvmvm {

namespace {

inline uint64_t rotl64(uint64_t x, int r) {
  return (x << r) | (x >> (64 - r));
}

inline uint32_t rotr32(uint32_t x, int r) {
  return (x >> r) | (x << (32 - r));
}

inline uint64_t readLE64(const uint8_t* p) {
  uint64_t v;
  std::memcpy(&v, p, sizeof(v));
  return v;
}

inline uint32_t readLE32(const uint8_t* p) {
  uint32_t v;
  std::memcpy(&v, p, sizeof(v));
  return v;
}

inline uint32_t readBE32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) |
         static_cast<uint32_t>(p[3]);
}

constexpr uint64_t kXXHPrime64_1 = 11400714785074694791ULL;
constexpr uint64_t kXXHPrime64_2 = 14029467366897019727ULL;
constexpr uint64_t kXXHPrime64_3 = 1609587929392839161ULL;
constexpr uint64_t kXXHPrime64_4 = 9650029242287828579ULL;
constexpr uint64_t kXXHPrime64_5 = 2870177450012600261ULL;

inline uint64_t xxh64Round(uint64_t acc, uint64_t input) {
  acc += input * kXXHPrime64_2;
  acc = rotl64(acc, 31);
  acc *= kXXHPrime64_1;
  return acc;
}

inline uint64_t xxh64MergeRound(uint64_t acc, uint64_t val) {
  val = xxh64Round(0, val);
  acc ^= val;
  acc = acc * kXXHPrime64_1 + kXXHPrime64_4;
  return acc;
}

constexpr std::array<uint32_t, 64> kSha256K = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

struct Sha256Ctx {
  uint32_t state[8] = {
      0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
      0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
  };
  uint64_t bit_len = 0;
  uint8_t buf[64] = {};
  size_t buf_len = 0;

  void transform(const uint8_t block[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
      w[i] = readBE32(block + i * 4);
    }
    for (int i = 16; i < 64; ++i) {
      uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
      uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = state[0];
    uint32_t b = state[1];
    uint32_t c = state[2];
    uint32_t d = state[3];
    uint32_t e = state[4];
    uint32_t f = state[5];
    uint32_t g = state[6];
    uint32_t h = state[7];

    for (int i = 0; i < 64; ++i) {
      uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
      uint32_t ch = (e & f) ^ ((~e) & g);
      uint32_t temp1 = h + S1 + ch + kSha256K[i] + w[i];
      uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
      uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      uint32_t temp2 = S0 + maj;

      h = g;
      g = f;
      f = e;
      e = d + temp1;
      d = c;
      c = b;
      b = a;
      a = temp1 + temp2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
  }

  void update(const uint8_t* data, size_t len) {
    bit_len += static_cast<uint64_t>(len) * 8ULL;
    size_t i = 0;
    if (buf_len > 0) {
      size_t take = std::min(len, 64 - buf_len);
      std::memcpy(buf + buf_len, data, take);
      buf_len += take;
      i += take;
      if (buf_len == 64) {
        transform(buf);
        buf_len = 0;
      }
    }
    while (i + 64 <= len) {
      transform(data + i);
      i += 64;
    }
    if (i < len) {
      buf_len = len - i;
      std::memcpy(buf, data + i, buf_len);
    }
  }

  void finish(uint8_t out[32]) {
    buf[buf_len++] = 0x80;
    if (buf_len > 56) {
      std::memset(buf + buf_len, 0, 64 - buf_len);
      transform(buf);
      buf_len = 0;
    }
    std::memset(buf + buf_len, 0, 56 - buf_len);
    for (int i = 0; i < 8; ++i) {
      buf[56 + i] = static_cast<uint8_t>((bit_len >> (56 - i * 8)) & 0xffu);
    }
    transform(buf);
    for (int i = 0; i < 8; ++i) {
      out[i * 4 + 0] = static_cast<uint8_t>((state[i] >> 24) & 0xffu);
      out[i * 4 + 1] = static_cast<uint8_t>((state[i] >> 16) & 0xffu);
      out[i * 4 + 2] = static_cast<uint8_t>((state[i] >> 8) & 0xffu);
      out[i * 4 + 3] = static_cast<uint8_t>(state[i] & 0xffu);
    }
  }
};

}  // namespace

uint64_t xxhash64(const void* data, size_t len, uint64_t seed) {
  const auto* p = static_cast<const uint8_t*>(data);
  const uint8_t* const end = p + len;
  uint64_t h64 = 0;

  if (len >= 32) {
    const uint8_t* const limit = end - 32;
    uint64_t v1 = seed + kXXHPrime64_1 + kXXHPrime64_2;
    uint64_t v2 = seed + kXXHPrime64_2;
    uint64_t v3 = seed + 0;
    uint64_t v4 = seed - kXXHPrime64_1;

    do {
      v1 = xxh64Round(v1, readLE64(p));
      p += 8;
      v2 = xxh64Round(v2, readLE64(p));
      p += 8;
      v3 = xxh64Round(v3, readLE64(p));
      p += 8;
      v4 = xxh64Round(v4, readLE64(p));
      p += 8;
    } while (p <= limit);

    h64 = rotl64(v1, 1) + rotl64(v2, 7) + rotl64(v3, 12) + rotl64(v4, 18);
    h64 = xxh64MergeRound(h64, v1);
    h64 = xxh64MergeRound(h64, v2);
    h64 = xxh64MergeRound(h64, v3);
    h64 = xxh64MergeRound(h64, v4);
  } else {
    h64 = seed + kXXHPrime64_5;
  }

  h64 += static_cast<uint64_t>(len);

  while (p + 8 <= end) {
    uint64_t k1 = xxh64Round(0, readLE64(p));
    h64 ^= k1;
    h64 = rotl64(h64, 27) * kXXHPrime64_1 + kXXHPrime64_4;
    p += 8;
  }
  if (p + 4 <= end) {
    h64 ^= static_cast<uint64_t>(readLE32(p)) * kXXHPrime64_1;
    h64 = rotl64(h64, 23) * kXXHPrime64_2 + kXXHPrime64_3;
    p += 4;
  }
  while (p < end) {
    h64 ^= static_cast<uint64_t>(*p) * kXXHPrime64_5;
    h64 = rotl64(h64, 11) * kXXHPrime64_1;
    ++p;
  }

  h64 ^= h64 >> 33;
  h64 *= kXXHPrime64_2;
  h64 ^= h64 >> 29;
  h64 *= kXXHPrime64_3;
  h64 ^= h64 >> 32;
  return h64;
}

uint64_t xxhash64(std::string_view s, uint64_t seed) {
  return xxhash64(s.data(), s.size(), seed);
}

void sha256Raw(const void* data, size_t len, uint8_t out[32]) {
  Sha256Ctx ctx;
  if (data && len > 0) {
    ctx.update(static_cast<const uint8_t*>(data), len);
  }
  ctx.finish(out);
}

std::string bytesToHex(const uint8_t* data, size_t len) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.resize(len * 2);
  for (size_t i = 0; i < len; ++i) {
    out[i * 2 + 0] = kHex[(data[i] >> 4) & 0x0fu];
    out[i * 2 + 1] = kHex[data[i] & 0x0fu];
  }
  return out;
}

std::string sha256Hex(const void* data, size_t len) {
  uint8_t digest[32];
  sha256Raw(data, len, digest);
  return bytesToHex(digest, sizeof(digest));
}

std::string sha256Hex(std::string_view s) {
  return sha256Hex(s.data(), s.size());
}

std::string demangleSymbol(std::string_view mangled) {
  if (mangled.empty()) return {};
  // Fast check: only invoke __cxa_demangle on Itanium C++ (_Z...) or legacy Rust (_ZN...).
  if (mangled.size() >= 2 && mangled[0] == '_' && mangled[1] == 'Z') {
    int status = 0;
    std::string tmp(mangled);
    char* demangled = abi::__cxa_demangle(tmp.c_str(), nullptr, nullptr, &status);
    if (status == 0 && demangled) {
      std::string out(demangled);
      std::free(demangled);
      return out;
    }
    std::free(demangled);
    return tmp;
  }
  return std::string(mangled);
}

std::string makeLocalCanonicalName(std::string_view module_id,
                                   std::string_view local_name) {
  std::string out;
  out.reserve(module_id.size() + 2 + local_name.size());
  out.append(module_id);
  out.append("::");
  out.append(local_name);
  return out;
}

std::string makeVersionedBodyName(std::string_view canonical_name,
                                  GenerationId generation) {
  std::string out;
  out.reserve(canonical_name.size() + 16);
  out.append(canonical_name);
  out.append("$llvmvm_v");
  out.append(std::to_string(generation));
  return out;
}

}  // namespace llvmvm
