#pragma once

#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "llvmvm/core/types.h"

namespace llvmvm::hotswap::json {

// Lightweight zero-dependency RFC-8259 JSON value, serializer, and recursive-descent parser.
struct Value {
  using Null = std::monostate;
  using Array = std::vector<Value>;
  using Object = std::map<std::string, Value, std::less<>>;
  using Storage = std::variant<Null, bool, int64_t, uint64_t, double, std::string, Array, Object>;

  Storage data;

  Value() : data(Null{}) {}
  Value(std::nullptr_t) : data(Null{}) {}
  Value(bool b) : data(b) {}
  Value(int v) : data(static_cast<int64_t>(v)) {}
  Value(int64_t v) : data(v) {}
  Value(uint32_t v) : data(static_cast<uint64_t>(v)) {}
  Value(uint64_t v) : data(v) {}
  Value(double v) : data(v) {}
  Value(const char* s) : data(std::string(s ? s : "")) {}
  Value(std::string s) : data(std::move(s)) {}
  Value(std::string_view s) : data(std::string(s)) {}
  Value(Array a) : data(std::move(a)) {}
  Value(Object o) : data(std::move(o)) {}

  static Value object() { return Value(Object{}); }
  static Value array() { return Value(Array{}); }

  bool isNull() const { return std::holds_alternative<Null>(data); }
  bool isBool() const { return std::holds_alternative<bool>(data); }
  bool isInt() const { return std::holds_alternative<int64_t>(data); }
  bool isUint() const { return std::holds_alternative<uint64_t>(data); }
  bool isNumber() const {
    return isInt() || isUint() || std::holds_alternative<double>(data);
  }
  bool isString() const { return std::holds_alternative<std::string>(data); }
  bool isArray() const { return std::holds_alternative<Array>(data); }
  bool isObject() const { return std::holds_alternative<Object>(data); }

  bool asBool(bool def = false) const {
    if (auto* p = std::get_if<bool>(&data)) return *p;
    return def;
  }

  int64_t asInt(int64_t def = 0) const {
    if (auto* p = std::get_if<int64_t>(&data)) return *p;
    if (auto* p = std::get_if<uint64_t>(&data)) return static_cast<int64_t>(*p);
    if (auto* p = std::get_if<double>(&data)) return static_cast<int64_t>(*p);
    return def;
  }

  uint64_t asUint(uint64_t def = 0) const {
    if (auto* p = std::get_if<uint64_t>(&data)) return *p;
    if (auto* p = std::get_if<int64_t>(&data)) return *p >= 0 ? static_cast<uint64_t>(*p) : def;
    if (auto* p = std::get_if<double>(&data)) return *p >= 0 ? static_cast<uint64_t>(*p) : def;
    return def;
  }

  double asDouble(double def = 0.0) const {
    if (auto* p = std::get_if<double>(&data)) return *p;
    if (auto* p = std::get_if<int64_t>(&data)) return static_cast<double>(*p);
    if (auto* p = std::get_if<uint64_t>(&data)) return static_cast<double>(*p);
    return def;
  }

  const std::string& asString() const {
    static const std::string kEmpty;
    if (auto* p = std::get_if<std::string>(&data)) return *p;
    return kEmpty;
  }

  const Array& asArray() const {
    static const Array kEmpty;
    if (auto* p = std::get_if<Array>(&data)) return *p;
    return kEmpty;
  }

  Array& asArrayMut() { return std::get<Array>(data); }

  const Object& asObject() const {
    static const Object kEmpty;
    if (auto* p = std::get_if<Object>(&data)) return *p;
    return kEmpty;
  }

  Object& asObjectMut() { return std::get<Object>(data); }

  const Value* get(std::string_view key) const {
    auto* obj = std::get_if<Object>(&data);
    if (!obj) return nullptr;
    auto it = obj->find(key);
    return it == obj->end() ? nullptr : &it->second;
  }

  Value& operator[](const std::string& key) {
    if (!isObject()) data = Object{};
    return std::get<Object>(data)[key];
  }
};

inline void appendEscapedString(std::string& out, std::string_view s) {
  out.push_back('"');
  for (unsigned char c : s) {
    switch (c) {
      case '"':  out.append("\\\""); break;
      case '\\': out.append("\\\\"); break;
      case '\b': out.append("\\b"); break;
      case '\f': out.append("\\f"); break;
      case '\n': out.append("\\n"); break;
      case '\r': out.append("\\r"); break;
      case '\t': out.append("\\t"); break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
          out.append(buf);
        } else {
          out.push_back(static_cast<char>(c));
        }
        break;
    }
  }
  out.push_back('"');
}

inline std::string quote(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 2);
  appendEscapedString(out, s);
  return out;
}

inline std::string formatHexPtr(const void* p) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "0x%llx",
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(p)));
  return buf;
}

inline void dumpImpl(const Value& v, std::string& out, int indent, int depth) {
  if (v.isNull()) {
    out.append("null");
  } else if (v.isBool()) {
    out.append(v.asBool() ? "true" : "false");
  } else if (v.isInt()) {
    out.append(std::to_string(std::get<int64_t>(v.data)));
  } else if (v.isUint()) {
    out.append(std::to_string(std::get<uint64_t>(v.data)));
  } else if (auto* d = std::get_if<double>(&v.data)) {
    if (!std::isfinite(*d)) {
      out.append("null");
    } else {
      std::ostringstream oss;
      oss << std::setprecision(15) << *d;
      out.append(oss.str());
    }
  } else if (v.isString()) {
    appendEscapedString(out, v.asString());
  } else if (v.isArray()) {
    const auto& arr = v.asArray();
    if (arr.empty()) {
      out.append("[]");
      return;
    }
    out.push_back('[');
    for (size_t i = 0; i < arr.size(); ++i) {
      if (i > 0) out.push_back(',');
      if (indent > 0) {
        out.push_back('\n');
        out.append(static_cast<size_t>((depth + 1) * indent), ' ');
      }
      dumpImpl(arr[i], out, indent, depth + 1);
    }
    if (indent > 0) {
      out.push_back('\n');
      out.append(static_cast<size_t>(depth * indent), ' ');
    }
    out.push_back(']');
  } else if (v.isObject()) {
    const auto& obj = v.asObject();
    if (obj.empty()) {
      out.append("{}");
      return;
    }
    out.push_back('{');
    bool first = true;
    for (const auto& [k, val] : obj) {
      if (!first) out.push_back(',');
      first = false;
      if (indent > 0) {
        out.push_back('\n');
        out.append(static_cast<size_t>((depth + 1) * indent), ' ');
      }
      appendEscapedString(out, k);
      out.append(indent > 0 ? ": " : ":");
      dumpImpl(val, out, indent, depth + 1);
    }
    if (indent > 0) {
      out.push_back('\n');
      out.append(static_cast<size_t>(depth * indent), ' ');
    }
    out.push_back('}');
  }
}

inline std::string dump(const Value& v, int indent = 0) {
  std::string out;
  out.reserve(256);
  dumpImpl(v, out, indent, 0);
  return out;
}

class Parser {
 public:
  explicit Parser(std::string_view input) : s_(input) {}

  Result<Value> parse() {
    skipWs();
    auto val = parseValue(0);
    if (!val.ok()) return val.error();
    skipWs();
    if (pos_ != s_.size()) {
      return Error::make(ErrorCode::ParseError, "trailing characters after JSON value");
    }
    return val;
  }

 private:
  static constexpr int kMaxDepth = 128;

  void skipWs() {
    while (pos_ < s_.size() &&
           (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\r' || s_[pos_] == '\n')) {
      ++pos_;
    }
  }

  Result<Value> parseValue(int depth) {
    if (depth > kMaxDepth) {
      return Error::make(ErrorCode::ParseError, "JSON nesting depth exceeded");
    }
    skipWs();
    if (pos_ >= s_.size()) {
      return Error::make(ErrorCode::ParseError, "unexpected end of JSON input");
    }
    char c = s_[pos_];
    if (c == '{') return parseObject(depth + 1);
    if (c == '[') return parseArray(depth + 1);
    if (c == '"') return parseString();
    if (c == 't') return parseLiteral("true", Value(true));
    if (c == 'f') return parseLiteral("false", Value(false));
    if (c == 'n') return parseLiteral("null", Value(nullptr));
    if (c == '-' || (c >= '0' && c <= '9')) return parseNumber();
    return Error::make(ErrorCode::ParseError,
                       std::string("unexpected character in JSON: '") + c + "'");
  }

  Result<Value> parseLiteral(std::string_view lit, Value val) {
    if (s_.substr(pos_, lit.size()) == lit) {
      pos_ += lit.size();
      return val;
    }
    return Error::make(ErrorCode::ParseError,
                       "invalid JSON literal expecting " + std::string(lit));
  }

  Result<std::string> parseRawString() {
    if (pos_ >= s_.size() || s_[pos_] != '"') {
      return Error::make(ErrorCode::ParseError, "expected '\"'");
    }
    ++pos_;
    std::string out;
    while (pos_ < s_.size()) {
      char c = s_[pos_++];
      if (c == '"') return out;
      if (c == '\\') {
        if (pos_ >= s_.size()) {
          return Error::make(ErrorCode::ParseError, "unterminated JSON escape");
        }
        char e = s_[pos_++];
        switch (e) {
          case '"':  out.push_back('"'); break;
          case '\\': out.push_back('\\'); break;
          case '/':  out.push_back('/'); break;
          case 'b':  out.push_back('\b'); break;
          case 'f':  out.push_back('\f'); break;
          case 'n':  out.push_back('\n'); break;
          case 'r':  out.push_back('\r'); break;
          case 't':  out.push_back('\t'); break;
          case 'u': {
            if (pos_ + 4 > s_.size()) {
              return Error::make(ErrorCode::ParseError, "truncated \\u escape");
            }
            uint32_t cp = 0;
            for (int i = 0; i < 4; ++i) {
              char h = s_[pos_++];
              cp <<= 4;
              if (h >= '0' && h <= '9') cp |= static_cast<uint32_t>(h - '0');
              else if (h >= 'a' && h <= 'f') cp |= static_cast<uint32_t>(h - 'a' + 10);
              else if (h >= 'A' && h <= 'F') cp |= static_cast<uint32_t>(h - 'A' + 10);
              else return Error::make(ErrorCode::ParseError, "invalid hex in \\u escape");
            }
            if (cp < 0x80) {
              out.push_back(static_cast<char>(cp));
            } else if (cp < 0x800) {
              out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
              out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            } else {
              out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
              out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
              out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
            break;
          }
          default:
            return Error::make(ErrorCode::ParseError,
                               std::string("unknown JSON escape \\") + e);
        }
      } else {
        out.push_back(c);
      }
    }
    return Error::make(ErrorCode::ParseError, "unterminated JSON string");
  }

  Result<Value> parseString() {
    auto r = parseRawString();
    if (!r.ok()) return r.error();
    return Value(std::move(r.value()));
  }

  Result<Value> parseNumber() {
    size_t start = pos_;
    bool is_neg = false;
    bool is_float = false;
    if (s_[pos_] == '-') {
      is_neg = true;
      ++pos_;
    }
    if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
      return Error::make(ErrorCode::ParseError, "invalid JSON number");
    }
    while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
    if (pos_ < s_.size() && s_[pos_] == '.') {
      is_float = true;
      ++pos_;
      if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
        return Error::make(ErrorCode::ParseError, "invalid JSON fraction");
      }
      while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
    }
    if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
      is_float = true;
      ++pos_;
      if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
      if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
        return Error::make(ErrorCode::ParseError, "invalid JSON exponent");
      }
      while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
    }
    std::string tok(s_.substr(start, pos_ - start));
    if (is_float) {
      char* end = nullptr;
      double v = std::strtod(tok.c_str(), &end);
      return Value(v);
    }
    if (is_neg) {
      char* end = nullptr;
      long long v = std::strtoll(tok.c_str(), &end, 10);
      return Value(static_cast<int64_t>(v));
    }
    char* end = nullptr;
    unsigned long long v = std::strtoull(tok.c_str(), &end, 10);
    if (v <= static_cast<unsigned long long>(INT64_MAX)) {
      return Value(static_cast<int64_t>(v));
    }
    return Value(static_cast<uint64_t>(v));
  }

  Result<Value> parseArray(int depth) {
    ++pos_;  // '['
    Value::Array arr;
    skipWs();
    if (pos_ < s_.size() && s_[pos_] == ']') {
      ++pos_;
      return Value(std::move(arr));
    }
    while (true) {
      auto elem = parseValue(depth);
      if (!elem.ok()) return elem.error();
      arr.push_back(std::move(elem.value()));
      skipWs();
      if (pos_ >= s_.size()) {
        return Error::make(ErrorCode::ParseError, "unterminated JSON array");
      }
      if (s_[pos_] == ']') {
        ++pos_;
        return Value(std::move(arr));
      }
      if (s_[pos_] != ',') {
        return Error::make(ErrorCode::ParseError, "expected ',' or ']' in JSON array");
      }
      ++pos_;
    }
  }

  Result<Value> parseObject(int depth) {
    ++pos_;  // '{'
    Value::Object obj;
    skipWs();
    if (pos_ < s_.size() && s_[pos_] == '}') {
      ++pos_;
      return Value(std::move(obj));
    }
    while (true) {
      skipWs();
      auto key = parseRawString();
      if (!key.ok()) return key.error();
      skipWs();
      if (pos_ >= s_.size() || s_[pos_] != ':') {
        return Error::make(ErrorCode::ParseError, "expected ':' in JSON object");
      }
      ++pos_;
      auto val = parseValue(depth);
      if (!val.ok()) return val.error();
      obj[std::move(key.value())] = std::move(val.value());
      skipWs();
      if (pos_ >= s_.size()) {
        return Error::make(ErrorCode::ParseError, "unterminated JSON object");
      }
      if (s_[pos_] == '}') {
        ++pos_;
        return Value(std::move(obj));
      }
      if (s_[pos_] != ',') {
        return Error::make(ErrorCode::ParseError, "expected ',' or '}' in JSON object");
      }
      ++pos_;
    }
  }

  std::string_view s_;
  size_t pos_ = 0;
};

inline Result<Value> parse(std::string_view input) {
  Parser p(input);
  return p.parse();
}

}  // namespace llvmvm::hotswap::json
