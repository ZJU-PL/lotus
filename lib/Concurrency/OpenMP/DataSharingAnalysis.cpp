#include "Concurrency/OpenMP/DataSharingAnalysis.h"

#include <cctype>
#include <deque>
#include <set>

#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Operator.h>
#include <llvm/Support/raw_ostream.h>

using namespace llvm;

namespace OpenMP {

namespace {

const Value *stripValue(const Value *value) {
  return value ? value->stripPointerCasts() : nullptr;
}

const Value *resolveRegionKey(const Value *value, const DataLayout &DL,
                              int64_t &offset, bool &has_precise_offset) {
  offset = 0;
  has_precise_offset = false;
  if (!value) {
    return nullptr;
  }

  std::deque<const Value *> worklist;
  std::set<const Value *> visited;
  worklist.push_back(value);
  const Value *resolved = nullptr;
  int64_t resolved_offset = 0;
  bool resolved_precise = false;

  while (!worklist.empty()) {
    const Value *current = worklist.front();
    worklist.pop_front();
    if (!current || !visited.insert(current).second) {
      continue;
    }

    current = stripValue(current);
    if (const auto *load = dyn_cast<LoadInst>(current)) {
      worklist.push_back(load->getPointerOperand());
      continue;
    }
    if (const auto *phi = dyn_cast<PHINode>(current)) {
      for (const Value *incoming : phi->incoming_values()) {
        worklist.push_back(incoming);
      }
      continue;
    }
    if (const auto *select = dyn_cast<SelectInst>(current)) {
      worklist.push_back(select->getTrueValue());
      worklist.push_back(select->getFalseValue());
      continue;
    }

    int64_t current_offset = 0;
    bool current_precise = false;
    const Value *base = nullptr;
    if (current->getType()->isPointerTy()) {
      if (const Value *base_with_offset =
              GetPointerBaseWithConstantOffset(current, current_offset, DL)) {
        base = stripValue(base_with_offset);
        if (!(isa<GEPOperator>(current) && base == stripValue(current))) {
          current_precise = true;
        }
      }
    }
    if (!base && current->getType()->isPointerTy()) {
      base = stripValue(getUnderlyingObject(current));
    }
    if (!base) {
      base = current;
    }

    if (!resolved) {
      resolved = base;
      resolved_offset = current_offset;
      resolved_precise = current_precise;
    } else if (resolved != base) {
      has_precise_offset = false;
      offset = 0;
      return nullptr;
    } else if (resolved_precise && current_precise &&
               resolved_offset != current_offset) {
      resolved_precise = false;
    }
  }

  offset = resolved_precise ? resolved_offset : 0;
  has_precise_offset = resolved_precise;
  return resolved;
}

} // namespace

DataSharingAnalysis::DataSharingAnalysis(Module &module) : m_module(module) {}

void DataSharingAnalysis::analyze() {
  m_variable_attributes.clear();
  m_region_entries.clear();
  m_entries.clear();
  scanGlobalAnnotations();
  for (auto &func : m_module) {
    scanFunctionArguments(func);
    inferOutlinedFunctionCaptures(func);
  }
}

DataSharingAttribute
DataSharingAnalysis::parseAttribute(const std::string &attr_str) {
  StringRef s(attr_str);
  s = s.ltrim(" \t\r\n");
  size_t end = 0;
  while (end < s.size() && (std::isalnum(static_cast<unsigned char>(s[end])) ||
                            s[end] == '_')) {
    ++end;
  }
  StringRef keyword = s.slice(0, end);
  if (keyword.equals_insensitive("firstprivate"))
    return DataSharingAttribute::Firstprivate;
  if (keyword.equals_insensitive("lastprivate"))
    return DataSharingAttribute::Lastprivate;
  if (keyword.equals_insensitive("private"))
    return DataSharingAttribute::Private;
  if (keyword.equals_insensitive("shared"))
    return DataSharingAttribute::Shared;
  if (keyword.equals_insensitive("copyin"))
    return DataSharingAttribute::Copyin;
  if (keyword.equals_insensitive("copyout"))
    return DataSharingAttribute::Copyout;
  if (keyword.equals_insensitive("linear"))
    return DataSharingAttribute::Linear;
  if (keyword.equals_insensitive("reduction"))
    return DataSharingAttribute::Reduction;
  return DataSharingAttribute::None;
}

void DataSharingAnalysis::scanGlobalAnnotations() {
  GlobalVariable *annotations =
      m_module.getGlobalVariable("llvm.global.annotations");
  if (!annotations || !annotations->hasInitializer()) {
    return;
  }

  const auto *array = dyn_cast<ConstantArray>(annotations->getInitializer());
  if (!array) {
    return;
  }

  for (unsigned i = 0; i < array->getNumOperands(); ++i) {
    const auto *cs = dyn_cast<ConstantStruct>(array->getOperand(i));
    if (!cs || cs->getNumOperands() < 2) {
      continue;
    }

    const Value *annot_target = cs->getOperand(0)->stripPointerCasts();
    const auto *annot_ptr =
        dyn_cast<GlobalVariable>(cs->getOperand(1)->stripPointerCasts());
    if (!annot_target || !annot_ptr || !annot_ptr->hasInitializer()) {
      continue;
    }

    const auto *annot_data =
        dyn_cast<ConstantDataArray>(annot_ptr->getInitializer());
    if (!annot_data || !annot_data->isString()) {
      continue;
    }

    StringRef annot_str = annot_data->getAsCString();
    if (!annot_str.startswith("omp ") && !annot_str.startswith("openmp ")) {
      continue;
    }

    std::string clause = annot_str.startswith("openmp ")
                             ? annot_str.substr(7).str()
                             : annot_str.substr(4).str();
    DataSharingAttribute attr = parseAttribute(clause);
    addEntry(annot_target, attr, clause);
  }
}

void DataSharingAnalysis::scanFunctionArguments(Function &func) {
  if (func.isDeclaration()) {
    return;
  }

  for (auto &arg : func.args()) {
    if (!arg.hasName()) {
      continue;
    }

    StringRef arg_name = arg.getName();
    if (!arg_name.contains(".omp.")) {
      continue;
    }

    DataSharingAttribute attr = DataSharingAttribute::None;
    std::string clause = "outlined-capture";
    if (arg_name.contains("firstprivate")) {
      attr = DataSharingAttribute::Firstprivate;
      clause = "firstprivate-name-hint";
    } else if (arg_name.contains("lastprivate")) {
      attr = DataSharingAttribute::Lastprivate;
      clause = "lastprivate-name-hint";
    } else if (arg_name.contains("private")) {
      attr = DataSharingAttribute::Private;
      clause = "private-name-hint";
    } else if (arg_name.contains("shared")) {
      attr = DataSharingAttribute::Shared;
      clause = "shared-name-hint";
    }

    if (attr != DataSharingAttribute::None) {
      addEntry(&arg, attr, clause, &func);
    }
  }
}

void DataSharingAnalysis::inferOutlinedFunctionCaptures(Function &func) {
  if (func.isDeclaration() || !func.hasName() ||
      func.getName().find(".omp_outlined") == StringRef::npos) {
    return;
  }

  for (Argument &arg : func.args()) {
    if (getAttribute(&arg) != DataSharingAttribute::None) {
      continue;
    }

    if (!arg.getType()->isPointerTy()) {
      addEntry(&arg, DataSharingAttribute::Firstprivate,
               "outlined-by-value-capture", &func);
      continue;
    }

    // Dereferencing a captured pointer describes the pointee, not the
    // data-sharing attribute of the pointer variable itself.  Without a
    // creator-side capture mapping or an explicit clause hint, leave the
    // source variable unresolved instead of guessing Shared/SharedNoModify.
  }
}

const Value *DataSharingAnalysis::canonicalizeValue(const Value *value) const {
  if (!value) {
    return nullptr;
  }
  value = value->stripPointerCasts();
  if (const auto *ce = dyn_cast<ConstantExpr>(value)) {
    if (ce->isCast()) {
      return canonicalizeValue(ce->getOperand(0));
    }
  }
  return value;
}

void DataSharingAnalysis::addEntry(const Value *variable,
                                   DataSharingAttribute attribute,
                                   const std::string &clause,
                                   const Value *region) {
  const Value *canonical = canonicalizeValue(variable);
  if (!canonical) {
    return;
  }

  auto existing = m_variable_attributes.find(canonical);
  if (existing == m_variable_attributes.end() ||
      existing->second == DataSharingAttribute::None) {
    m_variable_attributes[canonical] = attribute;
  } else if (existing->second != attribute) {
    auto isSharedLike = [](DataSharingAttribute attr) {
      return attr == DataSharingAttribute::Shared ||
             attr == DataSharingAttribute::SharedNoModify;
    };
    // Merge conflicting attributes conservatively: never downgrade a variable
    // known to be shared in some region to Private/Firstprivate/Lastprivate.
    if (isSharedLike(existing->second) || isSharedLike(attribute)) {
      m_variable_attributes[canonical] = DataSharingAttribute::Shared;
    } else if (attribute != DataSharingAttribute::None) {
      m_variable_attributes[canonical] = DataSharingAttribute::Shared;
    }
  }
  int64_t offset = 0;
  bool precise = false;
  const Value *base =
      resolveRegionKey(canonical, m_module.getDataLayout(), offset, precise);
  DataSharingEntry entry{canonical, attribute, clause, base, offset, precise};
  m_entries.push_back(entry);
  if (region) {
    m_region_entries[region].push_back(entry);
  }
}

bool DataSharingAnalysis::isPrivate(const Value *v) const {
  auto it = m_variable_attributes.find(canonicalizeValue(v));
  return it != m_variable_attributes.end() &&
         it->second == DataSharingAttribute::Private;
}

bool DataSharingAnalysis::isShared(const Value *v) const {
  auto it = m_variable_attributes.find(canonicalizeValue(v));
  return it != m_variable_attributes.end() &&
         (it->second == DataSharingAttribute::Shared ||
          it->second == DataSharingAttribute::SharedNoModify);
}

bool DataSharingAnalysis::isFirstprivate(const Value *v) const {
  auto it = m_variable_attributes.find(canonicalizeValue(v));
  return it != m_variable_attributes.end() &&
         it->second == DataSharingAttribute::Firstprivate;
}

DataSharingAttribute DataSharingAnalysis::getAttribute(const Value *v) const {
  auto it = m_variable_attributes.find(canonicalizeValue(v));
  if (it != m_variable_attributes.end())
    return it->second;
  return DataSharingAttribute::None;
}

std::vector<DataSharingEntry>
DataSharingAnalysis::getEntriesForRegion(const Value *region) const {
  auto by_region = m_region_entries.find(region);
  if (by_region != m_region_entries.end()) {
    return by_region->second;
  }
  std::vector<DataSharingEntry> result;
  for (const auto &entry : m_entries) {
    if (entry.variable == region)
      result.push_back(entry);
  }
  return result;
}
} // namespace OpenMP
