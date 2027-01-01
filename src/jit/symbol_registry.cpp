#include "llvmvm/jit/symbol_registry.h"

#include <fcntl.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <utility>

namespace llvmvm::jit {

std::atomic<SymbolRegistry*> SymbolRegistry::active_{nullptr};

struct SymbolRegistry::Table {
  TableId id = 0;
  uint64_t start = 0;
  uint64_t end = 0;
  uint64_t resource = 0;
  GenerationId generation = 1;
  std::string module;
  std::vector<Symbol> symbols;  // Sorted by offset.
};

struct SymbolRegistry::Node {
  const Table* table;
  std::atomic<Node*> next;
};

namespace {

// Strips the `$llvmvm_v<N>` body suffix and the `<module>::` prefix of renamed local functions.
std::string_view linkerName(std::string_view name, std::string_view module) {
  if (size_t p = name.rfind("$llvmvm_v"); p != std::string_view::npos) {
    name = name.substr(0, p);
  }
  if (name.size() > module.size() + 2 && name.starts_with(module) &&
      name.substr(module.size(), 2) == "::") {
    name.remove_prefix(module.size() + 2);
  }
  return name;
}

}  // namespace

SymbolRegistry::SymbolRegistry(uint64_t slab_base, size_t slab_size,
                               const hotswap::TrampolineTable* trampolines,
                               StubTargetFn stub_target)
    : slab_base_(slab_base),
      slab_size_(slab_size),
      trampolines_(trampolines),
      stub_target_(std::move(stub_target)),
      bucket_count_((slab_size >> kBucketShift) + 1) {
  buckets_ = std::make_unique<std::atomic<Node*>[]>(bucket_count_);
}

SymbolRegistry::~SymbolRegistry() {
  SymbolRegistry* self = this;
  active_.compare_exchange_strong(self, nullptr);
  for (size_t b = 0; b < bucket_count_; ++b) {
    for (Node* n = buckets_[b].load(); n;) delete std::exchange(n, n->next.load());
  }
  for (Node* n : retired_nodes_) delete n;
}

SymbolRegistry::TableId SymbolRegistry::add(std::string_view module_id, GenerationId generation,
                                            uint64_t start, uint64_t end,
                                            std::vector<Symbol> symbols, uint64_t resource) {
  if (symbols.empty() || start < slab_base_ || end > slab_base_ + slab_size_ || start >= end) {
    return 0;
  }
  auto table = std::make_unique<Table>();
  table->start = start;
  table->end = end;
  table->resource = resource;
  table->generation = generation;
  table->module = module_id;
  table->symbols = std::move(symbols);
  auto& syms = table->symbols;
  std::sort(syms.begin(), syms.end(), [](const Symbol& a, const Symbol& b) {
    return a.offset != b.offset ? a.offset < b.offset : (*a.name).compare(*b.name) < 0;
  });
  // Aliases share an address: keep the alphabetically first. Assembly labels have no size:
  // extend them to the next symbol.
  syms.erase(std::unique(syms.begin(), syms.end(),
                         [](const Symbol& a, const Symbol& b) { return a.offset == b.offset; }),
             syms.end());
  for (size_t i = 0; i < syms.size(); ++i) {
    const uint32_t limit = i + 1 < syms.size() ? syms[i + 1].offset
                                               : static_cast<uint32_t>(end - start);
    if (syms[i].size == 0 || syms[i].offset + syms[i].size > limit) {
      syms[i].size = limit - syms[i].offset;
    }
  }
  syms.shrink_to_fit();

  std::lock_guard<std::mutex> lock(mu_);
  freeRetiredLocked();
  table->id = tables_.size() + 1;
  for (size_t b = (start - slab_base_) >> kBucketShift;
       b <= (end - 1 - slab_base_) >> kBucketShift; ++b) {
    auto* node = new Node{table.get(), buckets_[b].load()};
    buckets_[b].store(node);
  }
  ++live_tables_;
  live_symbols_ += syms.size();
  if (perf_map_) writePerfMapLocked(*table);
  tables_.push_back(std::move(table));
  return tables_.size();
}

void SymbolRegistry::unlinkLocked(std::unique_ptr<Table> table) {
  for (size_t b = (table->start - slab_base_) >> kBucketShift;
       b <= (table->end - 1 - slab_base_) >> kBucketShift; ++b) {
    std::atomic<Node*>* link = &buckets_[b];
    while (Node* n = link->load()) {
      if (n->table == table.get()) {
        link->store(n->next.load());  // `n->next` stays intact for concurrent lookups.
        retired_nodes_.push_back(n);
        break;
      }
      link = &n->next;
    }
  }
  --live_tables_;
  live_symbols_ -= table->symbols.size();
  retired_tables_.push_back(std::move(table));
}

// A lookup that starts after the unlink can't reach retired tables, so once `readers_` has been
// seen at zero nothing references them. (All the atomics involved are seq_cst.)
void SymbolRegistry::freeRetiredLocked() {
  if (retired_tables_.empty() || readers_.load() != 0) return;
  for (Node* n : retired_nodes_) delete n;
  retired_nodes_.clear();
  retired_tables_.clear();
}

void SymbolRegistry::remove(TableId id) {
  std::lock_guard<std::mutex> lock(mu_);
  if (id == 0 || id > tables_.size() || !tables_[id - 1]) return;
  unlinkLocked(std::move(tables_[id - 1]));
  freeRetiredLocked();
}

void SymbolRegistry::removeResource(uint64_t resource) {
  if (resource == 0) return;
  std::lock_guard<std::mutex> lock(mu_);
  for (auto& t : tables_) {
    if (t && t->resource == resource) unlinkLocked(std::move(t));
  }
  freeRetiredLocked();
}

const SymbolRegistry::Table* SymbolRegistry::findTable(uintptr_t pc) const {
  if (pc < slab_base_ || pc >= slab_base_ + slab_size_) return nullptr;
  for (const Node* n = buckets_[(pc - slab_base_) >> kBucketShift].load(); n;
       n = n->next.load()) {
    if (pc >= n->table->start && pc < n->table->end) return n->table;
  }
  return nullptr;
}

bool SymbolRegistry::lookupAsyncSignalSafe(uintptr_t pc, const ReadGuard&, Match* out) const {
  const Table* t = findTable(pc);
  if (!t) return false;
  const uint32_t off = static_cast<uint32_t>(pc - t->start);
  size_t lo = 0, hi = t->symbols.size();
  while (lo < hi) {
    const size_t mid = (lo + hi) / 2;
    if (t->symbols[mid].offset <= off) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  if (lo == 0) return false;
  const Symbol& s = t->symbols[lo - 1];
  if (off - s.offset >= s.size) return false;
  const llvm::StringRef name = *s.name;
  out->module = t->module;
  out->symbol = linkerName(std::string_view(name.data(), name.size()), t->module);
  out->start = t->start + s.offset;
  out->size = s.size;
  out->table_start = t->start;
  out->generation = t->generation;
  return true;
}

std::optional<SymbolRegistry::SymbolInfo> SymbolRegistry::findStub(uintptr_t pc) {
  if (!trampolines_ || !stub_target_ || trampolines_->slotCount() == 0) return std::nullopt;
  const auto base = reinterpret_cast<uintptr_t>(trampolines_->getStubAddr(0));
  const size_t slot = (pc - base) / hotswap::TrampolineTable::kStubStrideBytes;
  if (pc < base || slot >= trampolines_->slotCount()) return std::nullopt;
  auto target = stub_target_(static_cast<SlotId>(slot));
  if (!target) return std::nullopt;

  SymbolInfo info;
  info.symbol = linkerName(target->symbol, target->module);
  info.module = std::move(target->module);
  info.size = hotswap::TrampolineTable::kStubStrideBytes;
  info.start = base + slot * info.size;
  info.base = base;
  ReadGuard guard(*this);
  if (const Table* t = findTable(
          reinterpret_cast<uintptr_t>(trampolines_->getTarget(static_cast<SlotId>(slot))))) {
    info.generation = t->generation;  // Already linked, and possibly hotswapped.
  }
  return info;
}

std::optional<SymbolRegistry::SymbolInfo> SymbolRegistry::find(uintptr_t pc) {
  ReadGuard guard(*this);
  Match m;
  if (!lookupAsyncSignalSafe(pc, guard, &m)) return findStub(pc);
  SymbolInfo info;
  info.symbol = m.symbol;
  info.module = m.module;
  info.start = m.start;
  info.size = m.size;
  info.base = m.table_start;
  info.generation = m.generation;
  return info;
}

std::optional<SymbolRegistry::SymbolInfo> SymbolRegistry::lookup(uintptr_t pc) {
  auto info = find(pc);
  if (info) info->demangled = demangleSymbol(info->symbol);
  return info;
}

std::optional<SymbolRegistry::StableSymbol> SymbolRegistry::lookupStable(uintptr_t pc) {
  auto info = find(pc);
  if (!info) return std::nullopt;
  std::lock_guard<std::mutex> lock(intern_mu_);
  StableSymbol s;
  s.symbol = interned_.insert(std::move(info->symbol)).first->c_str();
  s.module = interned_.insert(std::move(info->module)).first->c_str();
  s.start = reinterpret_cast<void*>(info->start);
  s.base = reinterpret_cast<void*>(info->base);
  s.size = info->size;
  return s;
}

void SymbolRegistry::writePerfMapLocked(const Table& t) {
  std::string text;
  char range[48];
  for (const Symbol& s : t.symbols) {
    const llvm::StringRef name = *s.name;
    std::snprintf(range, sizeof(range), "%llx %x ",
                  static_cast<unsigned long long>(t.start + s.offset), s.size);
    text += range;
    text += demangleSymbol(linkerName(std::string_view(name.data(), name.size()), t.module));
    text += '\n';
  }
  // Reopened every time: guests such as Chromium's child processes close descriptors they don't
  // recognize. O_NOFOLLOW because /tmp is shared and the name is predictable.
  const std::string path = "/tmp/perf-" + std::to_string(::getpid()) + ".map";
  const int fd = ::open(path.c_str(),
                        O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) return;
  for (size_t off = 0; off < text.size();) {
    const ssize_t n = ::write(fd, text.data() + off, text.size() - off);
    if (n <= 0) break;
    off += static_cast<size_t>(n);
  }
  ::close(fd);
}

void SymbolRegistry::enablePerfMap() {
  std::lock_guard<std::mutex> lock(mu_);
  perf_map_ = true;
  // Drop a stale map left behind by an earlier process with this PID.
  ::unlink(("/tmp/perf-" + std::to_string(::getpid()) + ".map").c_str());
  for (const auto& t : tables_) {
    if (t) writePerfMapLocked(*t);
  }
}

void SymbolRegistry::lockForFork() {
  mu_.lock();
  intern_mu_.lock();
}

void SymbolRegistry::unlockAfterForkParent() {
  intern_mu_.unlock();
  mu_.unlock();
}

void SymbolRegistry::unlockAfterForkChild() {
  readers_.store(0);  // Lookups in progress belonged to threads that don't exist here.
  const bool perf_map = perf_map_;
  unlockAfterForkParent();
  if (perf_map) enablePerfMap();
}

size_t SymbolRegistry::tableCount() const {
  std::lock_guard<std::mutex> lock(mu_);
  return live_tables_;
}

size_t SymbolRegistry::symbolCount() const {
  std::lock_guard<std::mutex> lock(mu_);
  return live_symbols_;
}

// ============================================================================
// Async-signal-safe Itanium demangler
// ============================================================================

namespace {

class SignalSafeDemangler {
 public:
  SignalSafeDemangler(std::string_view in, char* out, size_t cap) : in_(in), out_(out), cap_(cap) {}

  // Parses `_Z <encoding>` and ignores the parameter types that follow the name.
  bool run() {
    if (!eat("_Z")) return false;
    if (eat("GR") || eat("GV")) put("guard for ");
    if (eat("TV")) put("vtable for ");
    if (eat("Th") || eat("Tv")) {  // Virtual thunk: `h <offset> _` or `v <offset> _ <offset> _`.
      const bool v = in_[pos_ - 1] == 'v';
      put("thunk to ");
      if (!skipPast('_') || (v && !skipPast('_'))) return false;
    }
    return name(0) && len_ > 0;
  }
  size_t length() const { return len_; }

 private:
  static constexpr int kMaxDepth = 32;

  bool end() const { return pos_ >= in_.size(); }
  char peek(size_t n = 0) const { return pos_ + n < in_.size() ? in_[pos_ + n] : '\0'; }
  static bool isDigit(char c) { return c >= '0' && c <= '9'; }
  bool eat(std::string_view s) {
    if (in_.substr(std::min(pos_, in_.size())).substr(0, s.size()) != s) return false;
    pos_ += s.size();
    return true;
  }
  bool skipPast(char c) {
    while (!end()) {
      if (in_[pos_++] == c) return true;
    }
    return false;
  }
  void put(std::string_view s) {
    for (char c : s) {
      if (muted_ == 0 && len_ + 1 < cap_) out_[len_++] = c;
    }
  }

  bool number(size_t* n) {
    if (!isDigit(peek())) return false;
    *n = 0;
    while (isDigit(peek())) {
      *n = *n * 10 + static_cast<size_t>(in_[pos_++] - '0');
      if (*n > in_.size()) return false;
    }
    return true;
  }

  bool identifier() {
    size_t n = 0;
    if (!number(&n) || n == 0 || pos_ + n > in_.size()) return false;
    std::string_view id = in_.substr(pos_, n);
    pos_ += n;
    if (id.starts_with("_GLOBAL__N")) id = "(anonymous namespace)";
    put(id);
    last_ = id;
    return true;
  }

  // `S_`, `S<seq>_`, or a standard abbreviation. Substitutions aren't tracked, so a
  // back-reference to an earlier component prints as "...".
  bool substitution() {
    if (!eat("S")) return false;
    static constexpr struct { char c; std::string_view s; } kStd[] = {
        {'t', "std"}, {'a', "std::allocator"}, {'b', "std::basic_string"}, {'s', "std::string"},
        {'i', "std::istream"}, {'o', "std::ostream"}, {'d', "std::iostream"}};
    for (const auto& k : kStd) {
      if (peek() == k.c) {
        ++pos_;
        put(k.s);
        last_ = k.s.size() > 5 ? k.s.substr(5) : k.s;
        return true;
      }
    }
    put("...");
    last_ = "...";
    return skipPast('_');
  }

  bool operatorName() {
    static constexpr struct { std::string_view code, text; } kOps[] = {
        {"nw", " new"}, {"na", " new[]"}, {"dl", " delete"}, {"da", " delete[]"}, {"pl", "+"},
        {"mi", "-"}, {"ml", "*"}, {"dv", "/"}, {"rm", "%"}, {"eo", "^"}, {"an", "&"},
        {"or", "|"}, {"co", "~"}, {"nt", "!"}, {"aS", "="}, {"lt", "<"}, {"gt", ">"},
        {"pL", "+="}, {"mI", "-="}, {"mL", "*="}, {"dV", "/="}, {"rM", "%="}, {"eO", "^="},
        {"aN", "&="}, {"oR", "|="}, {"ls", "<<"}, {"rs", ">>"}, {"lS", "<<="}, {"rS", ">>="},
        {"eq", "=="}, {"ne", "!="}, {"le", "<="}, {"ge", ">="}, {"ss", "<=>"}, {"aa", "&&"},
        {"oo", "||"}, {"pp", "++"}, {"mm", "--"}, {"cm", ","}, {"pm", "->*"}, {"pt", "->"},
        {"cl", "()"}, {"ix", "[]"}, {"de", "*"}, {"ad", "&"}, {"ps", "+"}, {"ng", "-"}};
    for (const auto& op : kOps) {
      if (eat(op.code)) {
        put("operator");
        put(op.text);
        return true;
      }
    }
    return false;
  }

  // Consumes `I <args> E`.
  bool templateArgs(int depth) {
    if (!eat("I")) return false;
    put("<");
    if (!eat("E")) {
      put("...");
      ++muted_;
      const std::string_view saved = last_;
      bool ok = true;
      while (ok && !eat("E")) ok = !end() && templateArg(depth + 1);
      last_ = saved;
      --muted_;
      if (!ok) return false;
    }
    put(">");
    return true;
  }

  bool templateArg(int depth) {
    if (depth > kMaxDepth) return false;
    if (eat("J")) {  // Argument pack
      while (!eat("E")) {
        if (end() || !templateArg(depth + 1)) return false;
      }
      return true;
    }
    if (eat("L")) {  // Literal: a mangled name, or a type followed by its value
      if (eat("_Z")) return name(depth + 1) && skipPast('E');
      return type(depth + 1) && skipPast('E');
    }
    if (peek() == 'X') return false;  // Arbitrary expression
    return type(depth + 1);
  }

  // Consumes one type. Only used while output is muted.
  bool type(int depth) {
    if (depth > kMaxDepth || end()) return false;
    const char c = peek();
    if (isDigit(c) || c == 'N' || c == 'Z') return name(depth + 1);
    if (c == 'S') {
      if (peek(1) == 't') return name(depth + 1);
      return substitution() && (peek() != 'I' || templateArgs(depth + 1));
    }
    if (c == 'T') {
      return skipPast('_') && (peek() != 'I' || templateArgs(depth + 1));
    }
    ++pos_;
    switch (c) {
      case 'P': case 'R': case 'O': case 'K': case 'V': case 'r': case 'C': case 'G':
        return type(depth + 1);
      case 'F':  // Function type: return and parameter types, optional ref-qualifier
        while (!eat("E")) {
          if ((peek() == 'R' || peek() == 'O') && peek(1) == 'E') ++pos_;
          else if (end() || !type(depth + 1)) return false;
        }
        return true;
      case 'A':  // Array: `A <bound> _ <type>`
        return skipPast('_') && type(depth + 1);
      case 'M':  // Pointer to member: class type, member type
        return type(depth + 1) && type(depth + 1);
      case 'U':  // Vendor qualifier
        return identifier() && type(depth + 1);
      case 'D': {
        const char d = peek();
        ++pos_;
        if (d == 'p') return type(depth + 1);  // Pack expansion
        if (d == 'o') return type(depth + 1);  // noexcept function type
        // decltype(nullptr), auto, decltype(auto), char8/16/32_t, and half/decimal floats
        return std::string_view("nacusihfde").find(d) != std::string_view::npos;
      }
      default:
        return c >= 'a' && c <= 'z';  // Builtin type
    }
  }

  // One component of a (possibly nested) name.
  bool component(int depth) {
    while (eat("L")) {}  // Internal-linkage marker
    const char c = peek();
    if (isDigit(c)) {
      if (!identifier()) return false;
    } else if ((c == 'C' || c == 'D') && peek(1) >= '0' && peek(1) <= '9') {
      const std::string_view cls = last_;
      if (c == 'D') put("~");
      put(cls);
      pos_ += 2;
    } else if (c == 'S') {
      if (!substitution()) return false;
    } else if (c == 'T') {
      put("T");
      if (!skipPast('_')) return false;
    } else if (eat("Ul")) {  // Lambda: `Ul <params> E [<n>] _`
      put("{lambda}");
      ++muted_;
      bool ok = true;
      while (ok && !eat("E")) ok = !end() && type(depth + 1);
      --muted_;
      if (!ok || !skipPast('_')) return false;
    } else if (eat("Ut")) {
      put("{unnamed}");
      if (!skipPast('_')) return false;
    } else if (!operatorName()) {
      return false;
    }
    while (eat("B")) {  // ABI tag
      ++muted_;
      const bool ok = identifier();
      --muted_;
      if (!ok) return false;
    }
    return peek() != 'I' || templateArgs(depth + 1);
  }

  bool name(int depth) {
    if (depth > kMaxDepth) return false;
    if (eat("N")) {
      while (peek() == 'r' || peek() == 'V' || peek() == 'K') ++pos_;
      if (peek() == 'R' || peek() == 'O') ++pos_;
      for (bool first = true; !eat("E"); first = false) {
        if (end()) return false;
        if (!first) put("::");
        if (!component(depth + 1)) return false;
      }
      return true;
    }
    if (eat("Z")) {  // Local name: `Z <encoding> E <entity> [<discriminator>]`
      if (!name(depth + 1)) return false;
      ++muted_;
      bool ok = true;
      while (ok && !eat("E")) ok = !end() && type(depth + 1);
      --muted_;
      if (!ok) return false;
      put("::");
      if (eat("s")) {
        put("string literal");
        return true;
      }
      if (peek() == 'd') return false;
      return name(depth + 1);
    }
    if (eat("St")) put("std::");
    return component(depth + 1);
  }

  std::string_view in_;
  char* out_;
  size_t cap_;
  size_t pos_ = 0;
  size_t len_ = 0;
  int muted_ = 0;
  std::string_view last_;  // Most recent class name, for constructors and destructors.
};

}  // namespace

size_t demangleAsyncSignalSafe(std::string_view name, char* out, size_t out_size) {
  if (out_size == 0) return 0;
  SignalSafeDemangler d(name, out, out_size);
  size_t n = d.run() ? d.length() : 0;
  if (n == 0) {
    n = std::min(name.size(), out_size - 1);
    std::memcpy(out, name.data(), n);
  }
  out[n] = '\0';
  return n;
}

}  // namespace llvmvm::jit
