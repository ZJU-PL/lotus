#include "Dataflow/NPA/Domains/IntervalDomain.h"

namespace npa {
namespace {

bool apIntLess(const llvm::APInt &Lhs, const llvm::APInt &Rhs) {
  if (Lhs.getBitWidth() != Rhs.getBitWidth())
    return Lhs.getBitWidth() < Rhs.getBitWidth();
  return Lhs.ult(Rhs);
}

bool apIntEqual(const llvm::APInt &Lhs, const llvm::APInt &Rhs) {
  return Lhs.getBitWidth() == Rhs.getBitWidth() && Lhs.eq(Rhs);
}

std::size_t mixHash(std::size_t h, uint64_t k) {
  k += 0x9e3779b97f4a7c15ULL;
  k = (k ^ (k >> 30)) * 0xbf58476d1ce4e5b9ULL;
  k = (k ^ (k >> 27)) * 0x94d049bb133111ebULL;
  k ^= (k >> 31);
  return h ^ (k + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2));
}

} // namespace

bool IntervalOp::operator<(const IntervalOp &Other) const {
  if (kind != Other.kind)
    return kind < Other.kind;
  if (dest != Other.dest)
    return dest < Other.dest;
  if (lhs != Other.lhs)
    return lhs < Other.lhs;
  if (rhs != Other.rhs)
    return rhs < Other.rhs;
  if (cond != Other.cond)
    return cond < Other.cond;
  if (opcode != Other.opcode)
    return opcode < Other.opcode;
  if (bitWidth != Other.bitWidth)
    return bitWidth < Other.bitWidth;
  if (sourceBitWidth != Other.sourceBitWidth)
    return sourceBitWidth < Other.sourceBitWidth;
  if (ordering != Other.ordering)
    return ordering < Other.ordering;
  if (!apIntEqual(constant, Other.constant))
    return apIntLess(constant, Other.constant);
  return inputs < Other.inputs;
}

bool IntervalOp::operator==(const IntervalOp &Other) const {
  return dest == Other.dest && kind == Other.kind && lhs == Other.lhs &&
         rhs == Other.rhs && cond == Other.cond && opcode == Other.opcode &&
         bitWidth == Other.bitWidth && sourceBitWidth == Other.sourceBitWidth &&
         ordering == Other.ordering && inputs.size() == Other.inputs.size() &&
         apIntEqual(constant, Other.constant) && inputs == Other.inputs;
}

std::size_t IntervalOp::summaryHash() const {
  std::size_t h = (static_cast<std::size_t>(kind) << 4) |
                  static_cast<std::size_t>(ordering);
  h = mixHash(h, reinterpret_cast<uintptr_t>(dest));
  h = mixHash(h, reinterpret_cast<uintptr_t>(lhs));
  h = mixHash(h, reinterpret_cast<uintptr_t>(rhs));
  h = mixHash(h, reinterpret_cast<uintptr_t>(cond));
  h = mixHash(h, (static_cast<uint64_t>(opcode) << 32) | bitWidth);
  h = mixHash(h, (static_cast<uint64_t>(sourceBitWidth) << 32) |
                     constant.getBitWidth());
  if (constant.isSingleWord()) {
    h = mixHash(h, constant.getZExtValue());
  } else {
    const uint64_t *raw = constant.getRawData();
    const unsigned words = constant.getNumWords();
    for (unsigned i = 0; i < words; ++i)
      h = mixHash(h, raw[i]);
  }
  h = mixHash(h, inputs.size());
  for (const llvm::Value *V : inputs)
    h = mixHash(h, reinterpret_cast<uintptr_t>(V));
  return h;
}

bool IntervalOp::summaryCanBeOverwritten() const {
  switch (kind) {
  case Kind::AssignConst:
  case Kind::Copy:
  case Kind::Cast:
  case Kind::Binary:
  case Kind::Compare:
  case Kind::Forget:
    return true;
  case Kind::AssumeNotCases:
  case Kind::Select:
  case Kind::Phi:
    return false;
  }
  return false;
}

bool IntervalOp::summaryCanOverwritePrevious() const {
  return summaryCanBeOverwritten();
}

} // namespace npa
