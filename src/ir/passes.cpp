#include "llvmvm/ir/passes.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/BinaryFormat/Dwarf.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DebugInfo.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalAlias.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/SHA256.h>
#include <llvm/Support/raw_ostream.h>

namespace llvmvm::ir {

namespace {

std::string sha256OfString(llvm::StringRef s) {
  auto digest = llvm::SHA256::hash(
      llvm::ArrayRef<uint8_t>(reinterpret_cast<const uint8_t*>(s.data()),
                              s.size()));
  return llvm::toHex(digest, /*LowerCase=*/true);
}

constexpr uint64_t kMaxPreservableConstBytes = 4096;

bool typeContainsPointer(const llvm::Type* Ty,
                         llvm::SmallPtrSetImpl<const llvm::Type*>& visited) {
  if (!Ty) return true;
  if (Ty->isPointerTy()) return true;
  if (const auto* AT = llvm::dyn_cast<llvm::ArrayType>(Ty)) {
    return typeContainsPointer(AT->getElementType(), visited);
  }
  if (const auto* VT = llvm::dyn_cast<llvm::VectorType>(Ty)) {
    if (llvm::isa<llvm::ScalableVectorType>(VT)) return true;
    return typeContainsPointer(VT->getElementType(), visited);
  }
  if (const auto* ST = llvm::dyn_cast<llvm::StructType>(Ty)) {
    if (ST->isOpaque()) return true;
    if (!visited.insert(ST).second) return false;
    for (unsigned i = 0; i < ST->getNumElements(); ++i) {
      if (typeContainsPointer(ST->getElementType(i), visited)) return true;
    }
    return false;
  }
  return false;
}

bool serializePointerFreeConstant(const llvm::Constant* C,
                                  const llvm::DataLayout& DL,
                                  size_t offset,
                                  std::vector<uint8_t>& buf) {
  if (!C || !DL.isLittleEndian()) return false;
  llvm::Type* ty = C->getType();
  if (!ty || !ty->isSized()) return false;
  const llvm::TypeSize store_ts = DL.getTypeStoreSize(ty);
  if (store_ts.isScalable()) return false;
  const uint64_t store_sz = store_ts.getFixedValue();
  if (offset > buf.size() || store_sz > buf.size() - offset) return false;

  if (llvm::isa<llvm::ConstantAggregateZero>(C) || llvm::isa<llvm::UndefValue>(C)) {
    // Buffer is pre-zeroed (matches ELF .rodata zero-fill for zero/undef initializers).
    return true;
  }
  if (const auto* CI = llvm::dyn_cast<llvm::ConstantInt>(C)) {
    const unsigned bw = CI->getBitWidth();
    if (bw != 1 && bw != 8 && bw != 16 && bw != 32 && bw != 64 && bw != 128) {
      return false;
    }
    const uint64_t expected_sz = (bw == 1) ? 1u : (bw / 8u);
    const llvm::APInt& ap = CI->getValue();
    if (store_sz != expected_sz ||
        store_sz > ap.getNumWords() * sizeof(uint64_t)) {
      return false;
    }
    std::memcpy(buf.data() + offset, ap.getRawData(), store_sz);
    return true;
  }
  if (const auto* CFP = llvm::dyn_cast<llvm::ConstantFP>(C)) {
    const llvm::APInt bits = CFP->getValueAPF().bitcastToAPInt();
    const unsigned bw = bits.getBitWidth();
    if (bw != 16 && bw != 32 && bw != 64) return false;
    if (store_sz != bw / 8u ||
        store_sz > bits.getNumWords() * sizeof(uint64_t)) {
      return false;
    }
    std::memcpy(buf.data() + offset, bits.getRawData(), store_sz);
    return true;
  }
  if (const auto* CDS = llvm::dyn_cast<llvm::ConstantDataSequential>(C)) {
    llvm::StringRef raw = CDS->getRawDataValues();
    if (raw.size() != store_sz) return false;
    std::memcpy(buf.data() + offset, raw.data(), raw.size());
    return true;
  }
  if (const auto* CA = llvm::dyn_cast<llvm::ConstantArray>(C)) {
    const auto* AT = llvm::cast<llvm::ArrayType>(ty);
    const llvm::TypeSize stride_ts = DL.getTypeAllocSize(AT->getElementType());
    if (stride_ts.isScalable()) return false;
    const uint64_t elem_stride = stride_ts.getFixedValue();
    for (unsigned i = 0; i < CA->getNumOperands(); ++i) {
      if (!serializePointerFreeConstant(CA->getOperand(i), DL,
                                        offset + static_cast<size_t>(i) * elem_stride,
                                        buf)) {
        return false;
      }
    }
    return true;
  }
  if (const auto* CS = llvm::dyn_cast<llvm::ConstantStruct>(C)) {
    auto* ST = llvm::cast<llvm::StructType>(ty);
    const llvm::StructLayout* SL = DL.getStructLayout(ST);
    for (unsigned i = 0; i < CS->getNumOperands(); ++i) {
      const llvm::TypeSize fo = SL->getElementOffset(i);
      if (fo.isScalable()) return false;
      const uint64_t field_off = fo.getFixedValue();
      if (!serializePointerFreeConstant(CS->getOperand(i), DL,
                                        offset + static_cast<size_t>(field_off),
                                        buf)) {
        return false;
      }
    }
    return true;
  }
  if (const auto* CV = llvm::dyn_cast<llvm::ConstantVector>(C)) {
    const auto* FVT = llvm::dyn_cast<llvm::FixedVectorType>(ty);
    if (!FVT) return false;
    const llvm::TypeSize stride_ts = DL.getTypeAllocSize(FVT->getElementType());
    if (stride_ts.isScalable()) return false;
    const uint64_t elem_stride = stride_ts.getFixedValue();
    for (unsigned i = 0; i < CV->getNumOperands(); ++i) {
      if (!serializePointerFreeConstant(CV->getOperand(i), DL,
                                        offset + static_cast<size_t>(i) * elem_stride,
                                        buf)) {
        return false;
      }
    }
    return true;
  }
  return false;
}

std::optional<std::vector<uint8_t>> extractPreservableConstBytes(
    const llvm::GlobalVariable& GV,
    const llvm::DataLayout& DL,
    uint64_t size_bytes) {
  if (GV.hasLocalLinkage() || !GV.isConstant() || GV.isThreadLocal() ||
      !GV.hasInitializer() || GV.hasGlobalUnnamedAddr()) {
    return std::nullopt;
  }
  if (size_bytes == 0 || size_bytes > kMaxPreservableConstBytes) {
    return std::nullopt;
  }
  llvm::SmallPtrSet<const llvm::Type*, 8> visited;
  if (typeContainsPointer(GV.getValueType(), visited)) {
    return std::nullopt;
  }
  std::vector<uint8_t> buf(static_cast<size_t>(size_bytes), 0);
  if (!serializePointerFreeConstant(GV.getInitializer(), DL, 0, buf)) {
    return std::nullopt;
  }
  return buf;
}

LinkageKind toLinkageKind(llvm::GlobalValue::LinkageTypes L) {
  switch (L) {
    case llvm::GlobalValue::ExternalLinkage:
    case llvm::GlobalValue::AvailableExternallyLinkage:
    case llvm::GlobalValue::AppendingLinkage:
    case llvm::GlobalValue::ExternalWeakLinkage:
      return LinkageKind::External;
    case llvm::GlobalValue::WeakAnyLinkage:
    case llvm::GlobalValue::LinkOnceAnyLinkage:
      return LinkageKind::Weak;
    case llvm::GlobalValue::LinkOnceODRLinkage:
      return LinkageKind::LinkOnceODR;
    case llvm::GlobalValue::WeakODRLinkage:
      return LinkageKind::WeakODR;
    case llvm::GlobalValue::CommonLinkage:
      return LinkageKind::Common;
    case llvm::GlobalValue::InternalLinkage:
      return LinkageKind::Internal;
    case llvm::GlobalValue::PrivateLinkage:
      return LinkageKind::Private;
  }
  return LinkageKind::External;
}

bool isSpecialLlvmGlobal(llvm::StringRef name) {
  return name.starts_with("llvm.") || name.starts_with("llvmvm.");
}

bool isUsedBySpecialLlvmGlobalOnly(const llvm::Use& U) {
  const llvm::User* usr = U.getUser();
  // Walk up through ConstantAggregates / ConstantExprs to see if root is @llvm.used
  // or @llvm.compiler.used.
  llvm::SmallVector<const llvm::User*, 8> worklist{usr};
  llvm::SmallPtrSet<const llvm::User*, 8> visited;
  bool saw_global = false;
  while (!worklist.empty()) {
    const llvm::User* cur = worklist.pop_back_val();
    if (!visited.insert(cur).second) continue;
    if (const auto* GV = llvm::dyn_cast<llvm::GlobalVariable>(cur)) {
      saw_global = true;
      llvm::StringRef n = GV->getName();
      if (n != "llvm.used" && n != "llvm.compiler.used" &&
          n != "llvm.global_ctors" && n != "llvm.global_dtors") {
        return false;
      }
      continue;
    }
    if (llvm::isa<llvm::Constant>(cur)) {
      if (cur->use_empty()) return false;
      for (const llvm::User* parent : cur->users()) {
        worklist.push_back(parent);
      }
      continue;
    }
    return false;
  }
  return saw_global;
}

using TypeFpMemo = llvm::DenseMap<const llvm::Type*, std::string>;
using DITypeFpMemo = llvm::DenseMap<const llvm::DIType*, std::string>;

std::string computeTypeFingerprint(
    const llvm::Type* Ty,
    const llvm::DataLayout& DL,
    llvm::SmallPtrSetImpl<const llvm::Type*>& active,
    TypeFpMemo& memo) {
  if (!Ty) return "null";
  if (Ty->isVoidTy()) return "void";
  if (Ty->isPointerTy()) {
    unsigned as = Ty->getPointerAddressSpace();
    return as == 0 ? "ptr" : ("ptr_as" + std::to_string(as));
  }
  if (const auto* IT = llvm::dyn_cast<llvm::IntegerType>(Ty)) {
    return "i" + std::to_string(IT->getBitWidth());
  }
  if (Ty->isHalfTy()) return "half";
  if (Ty->isBFloatTy()) return "bfloat";
  if (Ty->isFloatTy()) return "float";
  if (Ty->isDoubleTy()) return "double";
  if (Ty->isX86_FP80Ty()) return "x86_fp80";
  if (Ty->isFP128Ty()) return "fp128";
  if (auto it = memo.find(Ty); it != memo.end()) {
    return it->second;
  }
  if (const auto* AT = llvm::dyn_cast<llvm::ArrayType>(Ty)) {
    std::string out = "[" + std::to_string(AT->getNumElements()) + "x" +
                      computeTypeFingerprint(AT->getElementType(), DL, active, memo) + "]";
    if (active.empty()) memo.try_emplace(Ty, out);
    return out;
  }
  if (const auto* VT = llvm::dyn_cast<llvm::VectorType>(Ty)) {
    auto ec = VT->getElementCount();
    std::string out = "<" + std::string(ec.isScalable() ? "vscale x " : "") +
                      std::to_string(ec.getKnownMinValue()) + "x" +
                      computeTypeFingerprint(VT->getElementType(), DL, active, memo) + ">";
    if (active.empty()) memo.try_emplace(Ty, out);
    return out;
  }
  if (const auto* ST = llvm::dyn_cast<llvm::StructType>(Ty)) {
    if (ST->isOpaque()) {
      return "opaque_struct:" +
             (ST->hasName() ? ST->getName().str() : std::string("anon"));
    }
    if (!active.insert(ST).second) {
      return "rec_struct:" +
             (ST->hasName() ? ST->getName().str() : std::string("anon"));
    }
    std::string out = ST->isPacked() ? "<{" : "{";
    for (unsigned i = 0; i < ST->getNumElements(); ++i) {
      if (i > 0) out.push_back(',');
      out.append(computeTypeFingerprint(ST->getElementType(i), DL, active, memo));
    }
    out.append(ST->isPacked() ? "}>" : "}");
    if (ST->isSized()) {
      out.append("@sz=");
      out.append(std::to_string(DL.getTypeAllocSize(const_cast<llvm::StructType*>(ST))));
    }
    active.erase(ST);
    if (active.empty()) memo.try_emplace(Ty, out);
    return out;
  }
  if (const auto* FT = llvm::dyn_cast<llvm::FunctionType>(Ty)) {
    std::string out = "fn(";
    for (unsigned i = 0; i < FT->getNumParams(); ++i) {
      if (i > 0) out.push_back(',');
      out.append(computeTypeFingerprint(FT->getParamType(i), DL, active, memo));
    }
    if (FT->isVarArg()) {
      if (FT->getNumParams() > 0) out.push_back(',');
      out.append("...");
    }
    out.append(")->");
    out.append(computeTypeFingerprint(FT->getReturnType(), DL, active, memo));
    if (active.empty()) memo.try_emplace(Ty, out);
    return out;
  }
  std::string s;
  llvm::raw_string_ostream os(s);
  Ty->print(os);
  return s;
}

hotswap::FunctionSignature extractFunctionSignature(
    const llvm::Function& F, const llvm::DataLayout& DL, TypeFpMemo& memo) {
  hotswap::FunctionSignature sig;
  sig.calling_conv = static_cast<uint32_t>(F.getCallingConv());
  sig.is_vararg = F.isVarArg();

  llvm::SmallPtrSet<const llvm::Type*, 8> active;
  sig.return_type_fp = computeTypeFingerprint(F.getReturnType(), DL, active, memo);

  const llvm::FunctionType* FT = F.getFunctionType();
  sig.param_fps.reserve(FT->getNumParams());
  for (unsigned i = 0; i < FT->getNumParams(); ++i) {
    active.clear();
    std::string fp = computeTypeFingerprint(FT->getParamType(i), DL, active, memo);
    if (llvm::Type* sret_ty = F.getParamStructRetType(i)) {
      active.clear();
      fp.append("[sret:");
      fp.append(computeTypeFingerprint(sret_ty, DL, active, memo));
      fp.push_back(']');
    }
    if (llvm::Type* byval_ty = F.getParamByValType(i)) {
      active.clear();
      fp.append("[byval:");
      fp.append(computeTypeFingerprint(byval_ty, DL, active, memo));
      if (auto align = F.getParamAlign(i)) {
        fp.append(",align=");
        fp.append(std::to_string(align->value()));
      }
      fp.push_back(']');
    }
    if (F.hasParamAttribute(i, llvm::Attribute::SExt)) fp.append("[sext]");
    if (F.hasParamAttribute(i, llvm::Attribute::ZExt)) fp.append("[zext]");
    sig.param_fps.push_back(std::move(fp));
  }
  return sig;
}

std::string formatDIFilePath(const llvm::DIFile* F) {
  if (!F) return {};
  llvm::StringRef dir = F->getDirectory();
  llvm::StringRef file = F->getFilename();
  if (file.empty()) return {};
  if (dir.empty() || file.starts_with("/")) return file.str();
  return (dir + "/" + file).str();
}

std::string computeDITypeFingerprint(
    const llvm::DIType* T,
    llvm::SmallPtrSetImpl<const llvm::Metadata*>& active,
    DITypeFpMemo& memo) {
  if (!T) return "void";
  if (auto it = memo.find(T); it != memo.end()) {
    return it->second;
  }
  if (!active.insert(T).second) {
    return "rec:" + T->getName().str();
  }
  std::string out;
  if (const auto* BT = llvm::dyn_cast<llvm::DIBasicType>(T)) {
    out = "basic:" + BT->getName().str() + ":" +
          std::to_string(BT->getSizeInBits());
  } else if (const auto* DT = llvm::dyn_cast<llvm::DIDerivedType>(T)) {
    unsigned tag = DT->getTag();
    if (tag == llvm::dwarf::DW_TAG_pointer_type ||
        tag == llvm::dwarf::DW_TAG_reference_type ||
        tag == llvm::dwarf::DW_TAG_rvalue_reference_type) {
      out = "ptr:" + std::to_string(DT->getSizeInBits());
    } else if (tag == llvm::dwarf::DW_TAG_typedef ||
               tag == llvm::dwarf::DW_TAG_const_type ||
               tag == llvm::dwarf::DW_TAG_volatile_type ||
               tag == llvm::dwarf::DW_TAG_restrict_type) {
      out = computeDITypeFingerprint(DT->getBaseType(), active, memo);
    } else {
      out = "derived(" + std::to_string(tag) + "):" +
            computeDITypeFingerprint(DT->getBaseType(), active, memo) + ":" +
            std::to_string(DT->getSizeInBits());
    }
  } else if (const auto* CT = llvm::dyn_cast<llvm::DICompositeType>(T)) {
    out = "composite(" + std::to_string(CT->getTag()) + "):" +
          CT->getName().str() + ":" + std::to_string(CT->getSizeInBits());
  } else if (const auto* ST = llvm::dyn_cast<llvm::DISubroutineType>(T)) {
    out = "subroutine";
    (void)ST;
  } else {
    out = "di:" + T->getName().str() + ":" + std::to_string(T->getSizeInBits());
  }
  active.erase(T);
  if (active.empty()) memo.try_emplace(T, out);
  return out;
}

std::string computeTypeSchemaLayoutHash(const hotswap::TypeSchema& schema) {
  std::string buf;
  buf.reserve(schema.type_name.size() + 32 + schema.fields.size() * 48);
  buf.append(schema.type_name);
  buf.append("|sz=");
  buf.append(std::to_string(schema.size_bytes));
  buf.append("|al=");
  buf.append(std::to_string(schema.alignment));
  buf.append(schema.from_dwarf ? "|dw=1" : "|dw=0");
  for (const auto& f : schema.fields) {
    buf.push_back('|');
    buf.append(f.name);
    buf.push_back('@');
    buf.append(std::to_string(f.offset_bits));
    buf.push_back(':');
    buf.append(std::to_string(f.size_bits));
    buf.push_back(':');
    buf.append(f.type_fingerprint);
  }
  return sha256OfString(buf);
}

std::string describeVTableEntry(const llvm::Constant* C,
                                const std::string& module_id) {
  if (!C) return "<null>";
  if (llvm::isa<llvm::ConstantPointerNull>(C)) return "<null>";
  if (const auto* CI = llvm::dyn_cast<llvm::ConstantInt>(C)) {
    return "<offset:" + std::to_string(CI->getSExtValue()) + ">";
  }
  const llvm::Value* stripped = C->stripPointerCasts();
  if (const auto* F = llvm::dyn_cast<llvm::Function>(stripped)) {
    if (F->hasLocalLinkage()) {
      return makeLocalCanonicalName(module_id, F->getName());
    }
    return F->getName().str();
  }
  if (const auto* GA = llvm::dyn_cast<llvm::GlobalAlias>(stripped)) {
    return GA->getName().str();
  }
  if (const auto* GV = llvm::dyn_cast<llvm::GlobalVariable>(stripped)) {
    return "<global:" + GV->getName().str() + ">";
  }
  if (const auto* CE = llvm::dyn_cast<llvm::ConstantExpr>(C)) {
    if (CE->getOpcode() == llvm::Instruction::GetElementPtr &&
        CE->getNumOperands() > 0) {
      return describeVTableEntry(llvm::cast<llvm::Constant>(CE->getOperand(0)),
                                 module_id);
    }
    if (CE->getOpcode() == llvm::Instruction::IntToPtr &&
        CE->getNumOperands() > 0) {
      if (const auto* CI = llvm::dyn_cast<llvm::ConstantInt>(CE->getOperand(0))) {
        return "<offset:" + std::to_string(CI->getSExtValue()) + ">";
      }
    }
    if (CE->getOpcode() == llvm::Instruction::PtrToInt &&
        CE->getNumOperands() > 0) {
      return describeVTableEntry(llvm::cast<llvm::Constant>(CE->getOperand(0)),
                                 module_id);
    }
  }
  std::string s;
  llvm::raw_string_ostream os(s);
  C->printAsOperand(os, false);
  return s;
}

void collectVTableSlots(const llvm::Constant* C,
                        const std::string& module_id,
                        std::vector<std::string>& slots) {
  if (!C) return;
  if (const auto* CS = llvm::dyn_cast<llvm::ConstantStruct>(C)) {
    for (unsigned i = 0; i < CS->getNumOperands(); ++i) {
      collectVTableSlots(CS->getOperand(i), module_id, slots);
    }
    return;
  }
  if (const auto* CA = llvm::dyn_cast<llvm::ConstantArray>(C)) {
    for (unsigned i = 0; i < CA->getNumOperands(); ++i) {
      collectVTableSlots(CA->getOperand(i), module_id, slots);
    }
    return;
  }
  if (const auto* CAZ = llvm::dyn_cast<llvm::ConstantAggregateZero>(C)) {
    uint64_t n = CAZ->getElementCount().getFixedValue();
    for (uint64_t i = 0; i < n; ++i) slots.push_back("<null>");
    return;
  }
  slots.push_back(describeVTableEntry(C, module_id));
}

struct ParsedCtorEntry {
  uint32_t priority = 65535;
  llvm::Function* fn = nullptr;
  llvm::Constant* assoc_data = nullptr;
};

void collectFunctionsFromConstant(const llvm::Constant* C,
                                  uint32_t priority,
                                  std::vector<ParsedCtorEntry>& out) {
  if (!C) return;
  if (const auto* F = llvm::dyn_cast<llvm::Function>(C->stripPointerCasts())) {
    if (!F->isDeclaration()) {
      out.push_back({priority, const_cast<llvm::Function*>(F), nullptr});
    }
    return;
  }
  if (const auto* CA = llvm::dyn_cast<llvm::ConstantArray>(C)) {
    for (unsigned i = 0; i < CA->getNumOperands(); ++i) {
      collectFunctionsFromConstant(CA->getOperand(i), priority, out);
    }
    return;
  }
  if (const auto* CS = llvm::dyn_cast<llvm::ConstantStruct>(C)) {
    for (unsigned i = 0; i < CS->getNumOperands(); ++i) {
      collectFunctionsFromConstant(CS->getOperand(i), priority, out);
    }
    return;
  }
}

std::vector<ParsedCtorEntry> parseGlobalCtors(const llvm::Module& M) {
  std::vector<ParsedCtorEntry> out;
  if (const llvm::GlobalVariable* ctors_gv = M.getNamedGlobal("llvm.global_ctors");
      ctors_gv && ctors_gv->hasInitializer()) {
    if (const auto* arr =
            llvm::dyn_cast<llvm::ConstantArray>(ctors_gv->getInitializer())) {
      for (unsigned i = 0; i < arr->getNumOperands(); ++i) {
        const auto* st = llvm::dyn_cast<llvm::ConstantStruct>(arr->getOperand(i));
        if (!st || st->getNumOperands() < 2) continue;
        const auto* prio_ci =
            llvm::dyn_cast<llvm::ConstantInt>(st->getOperand(0));
        auto* fn = llvm::dyn_cast<llvm::Function>(
            st->getOperand(1)->stripPointerCasts());
        if (!fn || fn->isDeclaration()) continue;
        ParsedCtorEntry entry;
        entry.priority =
            prio_ci ? static_cast<uint32_t>(prio_ci->getZExtValue()) : 65535;
        entry.fn = fn;
        if (st->getNumOperands() >= 3) {
          entry.assoc_data = st->getOperand(2);
        }
        out.push_back(entry);
      }
    }
  }

  // Also discover constructors placed explicitly in `.init_array` / `.init_array.<prio>`
  // sections in bitcode (e.g. Rust `std`'s `ARGV_INIT_ARRAY` in `.init_array.00099`).
  for (const auto& GV : M.globals()) {
    if (!GV.hasInitializer() || !GV.hasSection()) continue;
    llvm::StringRef sec = GV.getSection();
    uint32_t prio = 65535;
    if (sec == ".init_array") {
      prio = 65535;
    } else if (sec.starts_with(".init_array.")) {
      uint32_t parsed = 65535;
      if (!sec.substr(12).getAsInteger(10, parsed)) {
        prio = parsed;
      }
    } else {
      continue;
    }
    collectFunctionsFromConstant(GV.getInitializer(), prio, out);
  }

  return out;
}

// Checks whether a static constructor function (or its intra-module helper callees)
// initializes any newly introduced mutable global NOT in `already_initialized`.
bool ctorTouchesNewGlobal(
    const llvm::Function* ctor_fn,
    const std::string& module_id,
    const std::unordered_set<std::string>& already_initialized,
    const std::unordered_map<std::string, void*>& preserved_globals,
    const std::unordered_set<std::string>& defined_mutable_globals) {
  if (!ctor_fn || ctor_fn->isDeclaration()) return false;
  llvm::SmallVector<const llvm::Function*, 8> worklist{ctor_fn};
  llvm::SmallPtrSet<const llvm::Function*, 16> visited;

  auto checkValue = [&](const llvm::Value* V) -> bool {
    if (!V) return false;
    const llvm::Value* base = V->stripPointerCasts();
    if (const auto* GV = llvm::dyn_cast<llvm::GlobalVariable>(base)) {
      if (isSpecialLlvmGlobal(GV->getName()) || GV->isConstant()) return false;
      std::string cname =
          GV->hasLocalLinkage() && !GV->getName().empty()
              ? makeLocalCanonicalName(module_id, GV->getName())
              : GV->getName().str();
      if (defined_mutable_globals.count(cname) &&
          !already_initialized.count(cname) &&
          !preserved_globals.count(cname)) {
        return true;
      }
    }
    return false;
  };

  while (!worklist.empty()) {
    const llvm::Function* F = worklist.pop_back_val();
    if (!visited.insert(F).second) continue;
    for (const auto& BB : *F) {
      for (const auto& I : BB) {
        if (const auto* CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
          if (const llvm::Function* callee = CB->getCalledFunction()) {
            if (!callee->isDeclaration() && !callee->isIntrinsic()) {
              worklist.push_back(callee);
            }
          }
        }
        for (const llvm::Use& op : I.operands()) {
          if (checkValue(op.get())) return true;
        }
      }
    }
  }
  return false;
}

std::string canonicalNameForFunction(const llvm::Function& F,
                                     const std::string& module_id) {
  if (!F.hasLocalLinkage()) return F.getName().str();
  return makeLocalCanonicalName(module_id, F.getName());
}

bool shouldFunctionHaveTrampoline(
    const llvm::Function& F,
    const std::unordered_set<const llvm::Function*>& ctor_fns,
    const std::unordered_set<const llvm::Function*>& aliased_fns) {
  if (F.isDeclaration() || F.isIntrinsic() || F.hasAvailableExternallyLinkage()) {
    return false;
  }
  if (!F.hasLocalLinkage()) return true;
  if (F.hasAddressTaken()) return true;
  if (ctor_fns.count(&F)) return true;
  if (aliased_fns.count(&F)) return true;
  return false;
}

}  // namespace

hotswap::ModuleMetadataExtract extractModuleMetadata(
    const llvm::Module& M,
    const std::string& module_id,
    const std::string& bitcode_sha256) {
  hotswap::ModuleMetadataExtract ext;
  const llvm::DataLayout& DL = M.getDataLayout();

  ext.provenance.module_id = module_id;
  ext.provenance.source_file = M.getSourceFileName();
  ext.provenance.bitcode_sha256 = bitcode_sha256;
  ext.provenance.generation = 1;

  // Walk DWARF debug info if present (skip entirely for `-g0` modules).
  llvm::DebugInfoFinder dif;
  if (!M.debug_compile_units().empty()) {
    dif.processModule(M);
  }
  TypeFpMemo type_memo;
  DITypeFpMemo di_type_memo;

  for (const llvm::DICompileUnit* CU : dif.compile_units()) {
    if (ext.provenance.producer.empty() && !CU->getProducer().empty()) {
      ext.provenance.producer = CU->getProducer().str();
    }
    if (ext.provenance.source_file.empty() && CU->getFile()) {
      ext.provenance.source_file = formatDIFilePath(CU->getFile());
    }
  }

  std::set<std::string> header_set;
  auto recordFile = [&](const llvm::DIFile* F) {
    std::string p = formatDIFilePath(F);
    if (!p.empty() && p != ext.provenance.source_file) {
      header_set.insert(std::move(p));
    }
  };
  for (const llvm::DICompileUnit* CU : dif.compile_units()) {
    recordFile(CU->getFile());
  }
  for (const llvm::DIScope* S : dif.scopes()) {
    if (S) recordFile(S->getFile());
  }
  for (const llvm::DISubprogram* SP : dif.subprograms()) {
    if (SP) recordFile(SP->getFile());
  }
  for (const llvm::DIType* T : dif.types()) {
    if (T) recordFile(T->getFile());
  }
  ext.provenance.included_headers.assign(header_set.begin(), header_set.end());

  // Identify ctor functions and aliased local functions so trampoline_bindings match
  // runHotswapRewritePass exactly.
  auto parsed_ctors = parseGlobalCtors(M);
  std::unordered_set<const llvm::Function*> ctor_fns;
  for (const auto& c : parsed_ctors) {
    ctor_fns.insert(c.fn);
    ext.ctors.emplace_back(c.priority, canonicalNameForFunction(*c.fn, module_id));
  }

  std::unordered_set<const llvm::Function*> aliased_fns;
  for (const auto& GA : M.aliases()) {
    if (const auto* target_f =
            llvm::dyn_cast<llvm::Function>(GA.getAliasee()->stripPointerCasts())) {
      if (!target_f->isDeclaration()) aliased_fns.insert(target_f);
    }
  }

  std::unordered_set<std::string> defined_set;
  std::unordered_set<std::string> referenced_set;

  // Functions
  for (const auto& F : M.functions()) {
    if (F.isIntrinsic()) continue;
    if (F.isDeclaration() || F.hasAvailableExternallyLinkage()) {
      if (!F.use_empty() && !F.getName().empty()) {
        referenced_set.insert(F.getName().str());
      }
      continue;
    }

    const bool hotswappable = shouldFunctionHaveTrampoline(F, ctor_fns, aliased_fns);
    const std::string canon_name = canonicalNameForFunction(F, module_id);

    // Collect DILocation::getInlinedAt() inlining provenance for every defined function.
    std::unordered_set<std::string> seen_inlined_in_f;
    for (const auto& BB : F) {
      for (const auto& I : BB) {
        const llvm::DebugLoc& dloc = I.getDebugLoc();
        if (!dloc) continue;
        const llvm::DILocation* loc = dloc.get();
        while (loc && loc->getInlinedAt()) {
          std::string callee_key;
          if (const auto* scope = loc->getScope()) {
            if (const auto* sp = scope->getSubprogram()) {
              if (!sp->getLinkageName().empty()) {
                callee_key = sp->getLinkageName().str();
              } else if (!sp->getName().empty()) {
                callee_key = sp->getName().str();
              }
            }
          }
          if (callee_key.empty()) {
            std::string fpath = formatDIFilePath(loc->getFile());
            if (!fpath.empty()) {
              callee_key = fpath + ":" + std::to_string(loc->getLine());
            }
          }
          if (!callee_key.empty() && seen_inlined_in_f.insert(callee_key).second) {
            ext.provenance.inlined_sites[callee_key].push_back(canon_name);
          }
          loc = loc->getInlinedAt();
        }
      }
    }

    if (!hotswappable) continue;

    hotswap::SymbolMetadata sym;
    sym.mangled_name = canon_name;
    sym.demangled_name = demangleSymbol(F.hasLocalLinkage() ? F.getName() : llvm::StringRef(canon_name));
    sym.module_id = module_id;
    sym.kind = SymbolKind::Function;
    sym.linkage = toLinkageKind(F.getLinkage());
    sym.generation = 1;
    sym.is_address_taken_local = F.hasLocalLinkage();
    sym.fn_sig = extractFunctionSignature(F, DL, type_memo);
    llvm::SmallPtrSet<const llvm::Type*, 8> active;
    sym.type_fingerprint = computeTypeFingerprint(F.getFunctionType(), DL, active, type_memo);

    if (const llvm::DISubprogram* SP = F.getSubprogram()) {
      sym.source_file = formatDIFilePath(SP->getFile());
      sym.source_line = SP->getLine();
    }

    defined_set.insert(canon_name);
    ext.trampoline_bindings.emplace_back(
        canon_name, makeVersionedBodyName(canon_name, 1));
    ext.symbols.push_back(std::move(sym));
  }

  // Global Aliases
  for (const auto& GA : M.aliases()) {
    if (GA.hasLocalLinkage() || GA.getName().empty()) continue;
    std::string alias_name = GA.getName().str();
    const llvm::Constant* aliasee = GA.getAliasee();
    const auto* target_f =
        aliasee ? llvm::dyn_cast<llvm::Function>(aliasee->stripPointerCasts())
                : nullptr;

    hotswap::SymbolMetadata sym;
    sym.mangled_name = alias_name;
    sym.demangled_name = demangleSymbol(alias_name);
    sym.module_id = module_id;
    sym.linkage = toLinkageKind(GA.getLinkage());
    sym.generation = 1;

    if (target_f && !target_f->isDeclaration()) {
      sym.kind = SymbolKind::Function;
      sym.fn_sig = extractFunctionSignature(*target_f, DL, type_memo);
      llvm::SmallPtrSet<const llvm::Type*, 8> active;
      sym.type_fingerprint =
          computeTypeFingerprint(target_f->getFunctionType(), DL, active, type_memo);
      std::string target_canon = canonicalNameForFunction(*target_f, module_id);
      ext.trampoline_bindings.emplace_back(
          alias_name, makeVersionedBodyName(target_canon, 1));
    } else {
      sym.kind = SymbolKind::Alias;
      llvm::SmallPtrSet<const llvm::Type*, 8> active;
      sym.type_fingerprint = computeTypeFingerprint(GA.getValueType(), DL, active, type_memo);
    }

    defined_set.insert(alias_name);
    ext.symbols.push_back(std::move(sym));
  }

  // Global Variables
  for (const auto& GV : M.globals()) {
    if (isSpecialLlvmGlobal(GV.getName())) continue;
    if (!GV.hasInitializer() || GV.hasAvailableExternallyLinkage()) {
      if (!GV.use_empty() && !GV.getName().empty()) {
        referenced_set.insert(GV.getName().str());
      }
      continue;
    }

    // Track all non-local globals AND local mutable globals (for hotswap state preservation).
    if (GV.hasLocalLinkage() && (GV.isConstant() || GV.getName().empty())) {
      continue;
    }

    std::string gname = GV.hasLocalLinkage()
                            ? makeLocalCanonicalName(module_id, GV.getName())
                            : GV.getName().str();

    hotswap::SymbolMetadata sym;
    sym.mangled_name = gname;
    sym.demangled_name = demangleSymbol(GV.hasLocalLinkage() ? GV.getName() : llvm::StringRef(gname));
    sym.module_id = module_id;
    sym.linkage = toLinkageKind(GV.getLinkage());
    sym.generation = 1;
    sym.is_constant = GV.isConstant();
    sym.is_tls = GV.isThreadLocal();
    sym.is_static_guard = llvm::StringRef(GV.getName()).starts_with("_ZGVZ");

    if (GV.isThreadLocal()) {
      sym.kind = SymbolKind::TLS;
    } else if (GV.getName().starts_with("_ZTV")) {
      sym.kind = SymbolKind::VTable;
      collectVTableSlots(GV.getInitializer(), module_id, sym.vtable_slots);
    } else if (GV.getName().starts_with("_ZTI") ||
               GV.getName().starts_with("_ZTS")) {
      sym.kind = SymbolKind::TypeInfo;
    } else if (GV.isConstant()) {
      sym.kind = SymbolKind::GlobalConst;
    } else {
      sym.kind = SymbolKind::GlobalVar;
    }

    llvm::Type* val_ty = GV.getValueType();
    if (val_ty && val_ty->isSized()) {
      sym.size_bytes = DL.getTypeAllocSize(val_ty);
      sym.alignment = static_cast<uint32_t>(
          DL.getValueOrABITypeAlignment(GV.getAlign(), val_ty).value());
    }
    if (sym.kind == SymbolKind::GlobalConst) {
      sym.const_init_bytes = extractPreservableConstBytes(GV, DL, sym.size_bytes);
    }
    llvm::SmallPtrSet<const llvm::Type*, 8> active;
    sym.type_fingerprint = computeTypeFingerprint(val_ty, DL, active, type_memo);

    defined_set.insert(gname);
    ext.symbols.push_back(std::move(sym));
  }

  ext.provenance.defined_symbols.assign(defined_set.begin(), defined_set.end());
  std::sort(ext.provenance.defined_symbols.begin(),
            ext.provenance.defined_symbols.end());
  ext.provenance.referenced_symbols.assign(referenced_set.begin(),
                                           referenced_set.end());
  std::sort(ext.provenance.referenced_symbols.begin(),
            ext.provenance.referenced_symbols.end());

  // Extract TypeSchemas: DWARF DICompositeType first, then LLVM StructType fallback.
  std::unordered_set<std::string> seen_type_names;
  for (const llvm::DIType* DT : dif.types()) {
    const auto* CT = llvm::dyn_cast<llvm::DICompositeType>(DT);
    if (!CT || CT->isForwardDecl()) continue;
    unsigned tag = CT->getTag();
    if (tag != llvm::dwarf::DW_TAG_structure_type &&
        tag != llvm::dwarf::DW_TAG_class_type &&
        tag != llvm::dwarf::DW_TAG_union_type) {
      continue;
    }
    std::string tname = !CT->getIdentifier().empty() ? CT->getIdentifier().str()
                                                     : CT->getName().str();
    if (tname.empty() || !seen_type_names.insert(tname).second) continue;

    hotswap::TypeSchema schema;
    schema.type_name = tname;
    schema.size_bytes = CT->getSizeInBits() / 8;
    schema.alignment = static_cast<uint32_t>(CT->getAlignInBits() / 8);
    schema.from_dwarf = true;

    for (const llvm::DINode* elem : CT->getElements()) {
      const auto* member = llvm::dyn_cast<llvm::DIDerivedType>(elem);
      if (!member) continue;
      unsigned mtag = member->getTag();
      if (mtag != llvm::dwarf::DW_TAG_member &&
          mtag != llvm::dwarf::DW_TAG_inheritance) {
        continue;
      }
      if (member->isStaticMember()) continue;
      hotswap::StructFieldSchema field;
      field.name = member->getName().str();
      if (field.name.empty() && mtag == llvm::dwarf::DW_TAG_inheritance) {
        field.name = "<base>";
      }
      field.offset_bits = member->getOffsetInBits();
      field.size_bits = member->getSizeInBits();
      llvm::SmallPtrSet<const llvm::Metadata*, 8> di_active;
      field.type_fingerprint =
          computeDITypeFingerprint(member->getBaseType(), di_active, di_type_memo);
      schema.fields.push_back(std::move(field));
    }

    schema.layout_hash = computeTypeSchemaLayoutHash(schema);
    ext.types.push_back(std::move(schema));
  }

  auto normalizeStructName = [](llvm::StringRef raw) -> llvm::StringRef {
    if (raw.starts_with("struct.")) return raw.substr(7);
    if (raw.starts_with("class.")) return raw.substr(6);
    if (raw.starts_with("union.")) return raw.substr(6);
    return raw;
  };
  auto splitNumericSuffix = [](llvm::StringRef name) -> std::pair<llvm::StringRef, bool> {
    const size_t dot = name.rfind('.');
    if (dot == llvm::StringRef::npos || dot == 0 || dot + 1 >= name.size()) {
      return {name, false};
    }
    for (size_t i = dot + 1; i < name.size(); ++i) {
      if (name[i] < '0' || name[i] > '9') return {name, false};
    }
    return {name.substr(0, dot), true};
  };

  // Pre-scan all identified structs (including opaque forward declarations) to detect
  // LLVM per-module numbered collision families (`Foo`, `Foo.0`, `Foo.1`) or duplicate
  // normalized names (`struct.Foo` + `class.Foo`). Distinct C++ template instantiations
  // share one bare LLVM struct name in emission order, so emitting the unnumbered entry
  // would falsely collide when -O0 emits instantiations in a different order than -O2.
  const auto identified_structs = M.getIdentifiedStructTypes();
  std::unordered_set<std::string> seen_struct_bases;
  std::unordered_set<std::string> collided_struct_bases;
  seen_struct_bases.reserve(identified_structs.size());
  for (llvm::StructType* ST : identified_structs) {
    if (!ST || !ST->hasName()) continue;
    llvm::StringRef norm_ref = normalizeStructName(ST->getName());
    auto [base_ref, has_num] = splitNumericSuffix(norm_ref);
    if (base_ref.empty()) continue;
    if (has_num) {
      collided_struct_bases.emplace(base_ref.data(), base_ref.size());
    } else if (!seen_struct_bases.emplace(base_ref.data(), base_ref.size()).second) {
      collided_struct_bases.emplace(base_ref.data(), base_ref.size());
    }
  }

  for (llvm::StructType* ST : identified_structs) {
    if (!ST || ST->isOpaque() || !ST->isSized() || !ST->hasName()) continue;
    llvm::StringRef norm_ref = normalizeStructName(ST->getName());
    auto [base_ref, has_num] = splitNumericSuffix(norm_ref);
    (void)base_ref;
    if (has_num) continue;
    std::string norm_name(norm_ref.data(), norm_ref.size());
    if (collided_struct_bases.count(norm_name)) continue;
    if (!seen_type_names.insert(norm_name).second) continue;

    const llvm::StructLayout* SL = DL.getStructLayout(ST);
    hotswap::TypeSchema schema;
    schema.type_name = norm_name;
    schema.size_bytes = SL->getSizeInBytes();
    schema.alignment = static_cast<uint32_t>(SL->getAlignment().value());
    schema.from_dwarf = false;

    for (unsigned i = 0; i < ST->getNumElements(); ++i) {
      llvm::Type* elem_ty = ST->getElementType(i);
      hotswap::StructFieldSchema field;
      field.name = "field_" + std::to_string(i);
      field.offset_bits = SL->getElementOffsetInBits(i);
      field.size_bits = elem_ty->isSized() ? DL.getTypeSizeInBits(elem_ty) : 0;
      llvm::SmallPtrSet<const llvm::Type*, 8> active;
      field.type_fingerprint = computeTypeFingerprint(elem_ty, DL, active, type_memo);
      schema.fields.push_back(std::move(field));
    }

    schema.layout_hash = computeTypeSchemaLayoutHash(schema);
    ext.types.push_back(std::move(schema));
  }

  return ext;
}

Error runLowerLTOIntrinsicsPass(llvm::Module& M) {
  llvm::LLVMContext& Ctx = M.getContext();
  llvm::ConstantInt* TrueVal = llvm::ConstantInt::getTrue(Ctx);

  // 1. Strip llvm.assume calls driven by llvm.type.test / llvm.public.type.test,
  //    and replace remaining type-test results with `i1 true`.
  auto lowerTypeTestFn = [&](llvm::Intrinsic::ID id) {
    llvm::Function* Fn = llvm::Intrinsic::getDeclarationIfExists(&M, id);
    if (!Fn) return;

    llvm::SmallVector<llvm::CallBase*, 32> calls;
    for (llvm::User* U : Fn->users()) {
      if (auto* CB = llvm::dyn_cast<llvm::CallBase>(U)) {
        calls.push_back(CB);
      }
    }

    llvm::SmallVector<llvm::Instruction*, 32> dead_assumes;
    for (llvm::CallBase* CB : calls) {
      for (llvm::User* U : CB->users()) {
        if (auto* assume_cb = llvm::dyn_cast<llvm::IntrinsicInst>(U)) {
          if (assume_cb->getIntrinsicID() == llvm::Intrinsic::assume) {
            dead_assumes.push_back(assume_cb);
          }
        }
      }
    }
    for (llvm::Instruction* AI : dead_assumes) {
      AI->eraseFromParent();
    }
    for (llvm::CallBase* CB : calls) {
      CB->replaceAllUsesWith(TrueVal);
      CB->eraseFromParent();
    }
    if (Fn->use_empty()) Fn->eraseFromParent();
  };

  lowerTypeTestFn(llvm::Intrinsic::type_test);
  lowerTypeTestFn(llvm::Intrinsic::public_type_test);

  // 2. Lower llvm.type.checked.load & llvm.type.checked.load.relative to direct
  //    vtable loads + `i1 true` (preserving dynamic virtual dispatch for hotswap).
  auto lowerCheckedLoadFn = [&](llvm::Intrinsic::ID id, bool is_relative) {
    llvm::Function* Fn = llvm::Intrinsic::getDeclarationIfExists(&M, id);
    if (!Fn) return;

    llvm::SmallVector<llvm::CallBase*, 16> calls;
    for (llvm::User* U : Fn->users()) {
      if (auto* CB = llvm::dyn_cast<llvm::CallBase>(U)) {
        calls.push_back(CB);
      }
    }

    for (llvm::CallBase* CB : calls) {
      llvm::IRBuilder<> IRB(CB);
      llvm::Value* vtable_ptr = CB->getArgOperand(0);
      llvm::Value* offset = CB->getArgOperand(1);
      llvm::Type* ptr_ty = CB->getType()->getStructElementType(0);

      llvm::Value* loaded_fn = nullptr;
      if (is_relative) {
        // Relative vtable entry: i32 signed offset relative to `vtable_ptr` stored at vtable_ptr + offset.
        llvm::Value* entry_ptr = IRB.CreatePtrAdd(vtable_ptr, offset);
        llvm::Value* rel_off =
            IRB.CreateLoad(IRB.getInt32Ty(), entry_ptr, "rel_vfunc_off");
        llvm::Value* rel_off64 = IRB.CreateSExt(rel_off, IRB.getInt64Ty());
        loaded_fn = IRB.CreatePtrAdd(vtable_ptr, rel_off64, "rel_vfunc");
      } else {
        llvm::Value* slot_ptr = IRB.CreatePtrAdd(vtable_ptr, offset);
        loaded_fn = IRB.CreateLoad(ptr_ty, slot_ptr, "vfunc");
      }

      llvm::Value* result = llvm::PoisonValue::get(CB->getType());
      result = IRB.CreateInsertValue(result, loaded_fn, {0});
      result = IRB.CreateInsertValue(result, TrueVal, {1});
      CB->replaceAllUsesWith(result);
      CB->eraseFromParent();
    }
    if (Fn->use_empty()) Fn->eraseFromParent();
  };

  lowerCheckedLoadFn(llvm::Intrinsic::type_checked_load, /*is_relative=*/false);
  lowerCheckedLoadFn(llvm::Intrinsic::type_checked_load_relative, /*is_relative=*/true);

  return Error::success();
}

Error runTLSModelPass(
    llvm::Module& M,
    const std::unordered_set<std::string>& native_elf_tls_symbols) {
  for (auto& GV : M.globals()) {
    if (!GV.isThreadLocal()) continue;
    // Always normalize to GeneralDynamicTLSModel so neither PIC JITLink nor
    // EmulatedTLS encounters LocalExec/InitialExec/LocalDynamic assumptions.
    GV.setThreadLocalMode(llvm::GlobalValue::GeneralDynamicTLSModel);
    if (native_elf_tls_symbols.count(GV.getName().str())) {
      if (!GV.hasLocalLinkage()) {
        GV.setVisibility(llvm::GlobalValue::DefaultVisibility);
        GV.setDSOLocal(false);
      }
    }
  }
  return Error::success();
}

Result<RewriteResult> runHotswapRewritePass(llvm::Module& M,
                                            const HotswapPassOptions& opts) {
  RewriteResult result;

  // Step 0: Demote available_externally definitions to external declarations so we
  // never emit duplicate bodies or bogus trampoline entries for inline copies.
  for (auto& F : M.functions()) {
    if (F.hasAvailableExternallyLinkage()) {
      F.deleteBody();
      F.setComdat(nullptr);
      F.setLinkage(llvm::GlobalValue::ExternalLinkage);
      F.setVisibility(llvm::GlobalValue::DefaultVisibility);
      F.setDSOLocal(false);
    }
  }
  for (auto& GV : M.globals()) {
    if (GV.hasAvailableExternallyLinkage()) {
      GV.setInitializer(nullptr);
      GV.setComdat(nullptr);
      GV.setLinkage(llvm::GlobalValue::ExternalLinkage);
      GV.setVisibility(llvm::GlobalValue::DefaultVisibility);
      GV.setDSOLocal(false);
    }
  }

  // Track mutable defined globals before mutating them so ctor filtering can inspect them.
  std::unordered_set<std::string> defined_mutable_globals;
  for (const auto& GV : M.globals()) {
    if (isSpecialLlvmGlobal(GV.getName()) || !GV.hasInitializer() || GV.isConstant()) {
      continue;
    }
    if (GV.hasLocalLinkage() && GV.getName().empty()) continue;
    std::string cname = GV.hasLocalLinkage()
                            ? makeLocalCanonicalName(opts.module_id, GV.getName())
                            : GV.getName().str();
    defined_mutable_globals.insert(std::move(cname));
  }

  // Step 1: Extract llvm.global_ctors and decide which constructors should execute.
  auto parsed_ctors = parseGlobalCtors(M);
  std::unordered_set<const llvm::Function*> active_ctor_fns;
  for (const auto& entry : parsed_ctors) {
    bool keep = true;
    if (opts.suppress_existing_ctors) {
      keep = ctorTouchesNewGlobal(entry.fn, opts.module_id,
                                  opts.already_initialized_globals,
                                  opts.preserved_globals,
                                  defined_mutable_globals);
    }
    if (keep) {
      active_ctor_fns.insert(entry.fn);
      result.ctors.emplace_back(
          entry.priority, canonicalNameForFunction(*entry.fn, opts.module_id));
    }
  }

  // Remove llvm.global_ctors from the IR module because InitRunner executes
  // constructors explicitly in strict (priority, link_order) order.
  if (auto* ctors_gv = M.getNamedGlobal("llvm.global_ctors")) {
    ctors_gv->eraseFromParent();
  }

  // Step 2: Handle globals (preserve compatible mutable globals / _ZGVZ* / _ZTV* / _ZTI* / _ZTS*,
  // promote file-scope local mutable globals, version RO constants on gen >= 2, and clear dso_local
  // on external declarations so system .so data uses GOT rather than out-of-range PC32).
  llvm::SmallVector<llvm::GlobalVariable*, 64> all_globals;
  for (auto& GV : M.globals()) {
    all_globals.push_back(&GV);
  }

  for (llvm::GlobalVariable* GV : all_globals) {
    if (isSpecialLlvmGlobal(GV->getName())) continue;

    if (!GV->hasInitializer()) {
      if (!GV->hasLocalLinkage()) {
        GV->setVisibility(llvm::GlobalValue::DefaultVisibility);
        GV->setDSOLocal(false);
      }
      continue;
    }

    const bool is_local = GV->hasLocalLinkage();
    const bool has_name = !GV->getName().empty();
    std::string canon_name;
    if (!is_local) {
      canon_name = GV->getName().str();
    } else if (!GV->isConstant() && has_name) {
      canon_name = makeLocalCanonicalName(opts.module_id, GV->getName());
    }

    // Preserve mutable globals, _ZGVZ* guards, _ZTV*, _ZTI*, _ZTS*, and thread_local
    // variables when requested during live hotswap (generation >= 2).
    if (!canon_name.empty() && opts.preserved_globals.count(canon_name)) {
      if (GV->getName() != canon_name) {
        GV->setName(canon_name);
      }
      GV->setInitializer(nullptr);
      GV->setComdat(nullptr);
      GV->setLinkage(llvm::GlobalValue::ExternalLinkage);
      GV->setVisibility(llvm::GlobalValue::DefaultVisibility);
      GV->setDSOLocal(false);
      continue;
    }

    if (is_local) {
      if (!GV->isConstant() && has_name) {
        // Promote local mutable global to external with canonical module-scoped name
        // so its live address is registered in JITDylib/MetadataStore for future hotswaps.
        GV->setName(canon_name);
        GV->setComdat(nullptr);
        GV->setLinkage(llvm::GlobalValue::ExternalLinkage);
        GV->setVisibility(llvm::GlobalValue::DefaultVisibility);
        GV->setDSOLocal(false);
      } else if (GV->isConstant() && opts.generation >= 2) {
        // Version RO constants (string literals .str.*, constant pools, jump tables)
        // so updated strings take effect immediately without racing old stack frames.
        std::string orig_name = has_name ? GV->getName().str() : "anon";
        std::string ver_name = "__llvmvm_const_v" +
                               std::to_string(opts.generation) + "_" + orig_name;
        GV->setName(ver_name);
        result.versioned_constants.push_back(ver_name);
      }
    } else {
      // Non-local defined global (gen 1 or newly added global in gen >= 2):
      if (GV->isConstant() && opts.generation >= 2 &&
          !GV->getName().starts_with("_ZTV") &&
          !GV->getName().starts_with("_ZTI") &&
          !GV->getName().starts_with("_ZTS") &&
          !GV->getName().starts_with("_ZTT") &&
          !GV->getName().starts_with("_ZTC")) {
        // Unpreserved non-local RO constant in gen >= 2: version as internal so updated
        // constant data takes effect in gen >= 2 without colliding with gen 1 in JITDylib.
        std::string ver_name = "__llvmvm_const_v" +
                               std::to_string(opts.generation) + "_" +
                               GV->getName().str();
        GV->setName(ver_name);
        GV->setComdat(nullptr);
        GV->setLinkage(llvm::GlobalValue::InternalLinkage);
        GV->setVisibility(llvm::GlobalValue::DefaultVisibility);
        GV->setDSOLocal(true);
        result.versioned_constants.push_back(ver_name);
        continue;
      }
      // Demote LinkOnce* to Weak* so LLVM never drops a global that external modules may reference.
      if (GV->getLinkage() == llvm::GlobalValue::LinkOnceODRLinkage) {
        GV->setLinkage(llvm::GlobalValue::WeakODRLinkage);
      } else if (GV->getLinkage() == llvm::GlobalValue::LinkOnceAnyLinkage) {
        GV->setLinkage(llvm::GlobalValue::WeakAnyLinkage);
      }
      GV->setVisibility(llvm::GlobalValue::DefaultVisibility);
    }
  }

  // Step 3: Collect GlobalAliases BEFORE rewriting functions.
  // - Function aliases (e.g. C++ C1->C2, D1->D2): bind the alias's canonical trampoline to the
  //   aliasee's versioned body symbol and replace internal uses with an external declaration.
  // - Data aliases whose aliasee was converted to an external declaration (preserved global):
  //   replace with an external GlobalVariable declaration so LLVM Verifier stays happy.
  llvm::SmallVector<llvm::GlobalAlias*, 32> all_aliases;
  for (auto& GA : M.aliases()) {
    all_aliases.push_back(&GA);
  }

  std::unordered_set<const llvm::Function*> aliased_local_fns;
  struct PendingFnAlias {
    llvm::GlobalAlias* alias = nullptr;
    llvm::Function* target_fn = nullptr;
    std::string alias_name;
  };
  llvm::SmallVector<PendingFnAlias, 16> fn_aliases;

  for (llvm::GlobalAlias* GA : all_aliases) {
    llvm::Constant* aliasee = GA->getAliasee();
    llvm::Value* stripped = aliasee ? aliasee->stripPointerCasts() : nullptr;

    if (auto* target_fn = llvm::dyn_cast_or_null<llvm::Function>(stripped)) {
      if (!target_fn->isDeclaration()) {
        if (target_fn->hasLocalLinkage()) aliased_local_fns.insert(target_fn);
        if (opts.rewrite_calls_through_trampolines && !GA->hasLocalLinkage() &&
            !GA->getName().empty()) {
          fn_aliases.push_back({GA, target_fn, GA->getName().str()});
        }
      }
    } else if (auto* target_gv =
                   llvm::dyn_cast_or_null<llvm::GlobalVariable>(stripped)) {
      if (target_gv->isDeclaration()) {
        // Aliasee was converted into a preserved external declaration; an LLVM alias
        // cannot target a declaration, so replace the alias with an external GV declaration.
        std::string aname = GA->getName().str();
        GA->setName("");
        auto* ext_gv = new llvm::GlobalVariable(
            M, GA->getValueType(), target_gv->isConstant(),
            llvm::GlobalValue::ExternalLinkage, nullptr, aname);
        ext_gv->setDSOLocal(false);
        ext_gv->setThreadLocalMode(target_gv->getThreadLocalMode());
        GA->replaceAllUsesWith(ext_gv);
        GA->eraseFromParent();
      }
    }
  }

  // Step 4: Rewrite hotswappable functions to emit versioned bodies `<canonical>$llvmvm_v<N>`
  // and route all internal/external calls & address-takes through `<canonical>`.
  llvm::SmallVector<llvm::Function*, 64> hotswappable_fns;
  for (auto& F : M.functions()) {
    if (F.isDeclaration()) {
      if (!F.isIntrinsic() && !F.hasLocalLinkage()) {
        F.setVisibility(llvm::GlobalValue::DefaultVisibility);
        F.setDSOLocal(false);
      }
      continue;
    }
    if (shouldFunctionHaveTrampoline(F, active_ctor_fns, aliased_local_fns)) {
      hotswappable_fns.push_back(&F);
    }
  }

  // Map original Function* -> its versioned body symbol name (for function aliases).
  std::unordered_map<const llvm::Function*, std::string> fn_to_body_name;

  if (opts.rewrite_calls_through_trampolines) {
    // First materialize external declarations for function aliases before renaming targets.
    for (auto& pfa : fn_aliases) {
      std::string target_canon =
          canonicalNameForFunction(*pfa.target_fn, opts.module_id);
      std::string target_body =
          makeVersionedBodyName(target_canon, opts.generation);
      pfa.alias->setName("");
      auto* alias_decl = llvm::Function::Create(
          pfa.target_fn->getFunctionType(), llvm::GlobalValue::ExternalLinkage,
          pfa.alias_name, &M);
      alias_decl->setCallingConv(pfa.target_fn->getCallingConv());
      alias_decl->setAttributes(pfa.target_fn->getAttributes());
      alias_decl->setVisibility(llvm::GlobalValue::DefaultVisibility);
      alias_decl->setDSOLocal(false);

      pfa.alias->replaceAllUsesWith(alias_decl);
      pfa.alias->eraseFromParent();

      result.trampoline_bindings.emplace_back(pfa.alias_name, target_body);
    }

    for (llvm::Function* F : hotswappable_fns) {
      const std::string canon_name = canonicalNameForFunction(*F, opts.module_id);
      const std::string body_name =
          makeVersionedBodyName(canon_name, opts.generation);
      fn_to_body_name[F] = body_name;

      // Ensure the versioned body symbol is always emitted and exported in the .o file.
      const auto orig_linkage = F->getLinkage();
      if (orig_linkage == llvm::GlobalValue::LinkOnceODRLinkage) {
        F->setLinkage(llvm::GlobalValue::WeakODRLinkage);
      } else if (orig_linkage == llvm::GlobalValue::LinkOnceAnyLinkage) {
        F->setLinkage(llvm::GlobalValue::WeakAnyLinkage);
      } else if (orig_linkage == llvm::GlobalValue::InternalLinkage ||
                 orig_linkage == llvm::GlobalValue::PrivateLinkage) {
        F->setLinkage(llvm::GlobalValue::ExternalLinkage);
      }
      F->setVisibility(llvm::GlobalValue::DefaultVisibility);
      F->setComdat(nullptr);
      F->setDSOLocal(false);

      // Rename body to `<canonical>$llvmvm_v<N>` first to free up `canon_name`.
      F->setName(body_name);

      // Create external declaration `<canonical>` representing the immutable TrampolineTable stub.
      auto* canon_decl = llvm::Function::Create(
          F->getFunctionType(), llvm::GlobalValue::ExternalLinkage, canon_name, &M);
      canon_decl->setCallingConv(F->getCallingConv());
      canon_decl->setAttributes(F->getAttributes());
      canon_decl->setVisibility(llvm::GlobalValue::DefaultVisibility);
      canon_decl->setDSOLocal(false);

      // Rewrite all call sites, vtable entries, and function-pointer address-takes to `<canonical>`,
      // leaving @llvm.used / @llvm.compiler.used anchored to the body so it is never discarded.
      F->replaceUsesWithIf(canon_decl, [](llvm::Use& U) {
        return !isUsedBySpecialLlvmGlobalOnly(U);
      });

      result.trampoline_bindings.emplace_back(canon_name, body_name);
    }
  } else {
    // Non-trampoline fallback (still promote local ctors so InitRunner can find them).
    for (llvm::Function* F : hotswappable_fns) {
      if (F->hasLocalLinkage()) {
        std::string canon_name = canonicalNameForFunction(*F, opts.module_id);
        F->setName(canon_name);
        F->setLinkage(llvm::GlobalValue::ExternalLinkage);
        F->setVisibility(llvm::GlobalValue::DefaultVisibility);
      }
    }
  }

  return result;
}

}  // namespace llvmvm::ir
