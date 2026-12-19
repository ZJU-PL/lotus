//===-- Verification/Plasma/Domain/Numeric/BitVector/BitVectorMemoryEqualityDomain.h -===//
//
// BVME = V[M, U, C_m, C_E]: bit-vector memory/equality view-product domain
// (TR-1789 Defn. 6) with EUF (Alg. 1), store/load forwarding, and endian-aware
// byte-overlap reduction (TR-1789 Example 6).
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/raw_ostream.h"

#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Core/DomainTransform.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorDetail.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorEqualityDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorMemoryDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/ViewProductDomain.h"
#include "Verification/Plasma/Domain/Primitives/Integer.h"
#include "Verification/Plasma/Domain/Primitives/IntervalValue.h"
#include "Verification/Plasma/Domain/Primitives/LinearConstraints.h"
#include "Verification/Plasma/Domain/Primitives/MachineInteger.h"
#include "Verification/Plasma/Support/Transition.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace lotus {
namespace plasma {

/// EUF (TR-1789 Alg. 1) plus store-to-load / store-to-store consistency and
/// endian-aware byte-overlap reduction (generalizing TR-1789 Example 6).
inline void
reduceBitVectorMemoryEquality(BitVectorMemoryState &memory,
                              BitVectorEqualityState &equalities,
                              BitVectorMemoryEndianness endianness) {
  if (memory.isBottom() || equalities.isBottom()) {
    memory.setBottom(true);
    equalities.setBottom(true);
    return;
  }

  BitVectorEqualityDomain eqDomain;
  auto addressWidthOf = [&](const LinearExpression &a,
                            const LinearExpression &b) -> unsigned {
    unsigned w = std::max(BitVectorEqualityState::inferWidth(a),
                          BitVectorEqualityState::inferWidth(b));
    if (!w) {
      for (std::size_t i = 0; i < equalities.equalities().size(); ++i)
        w = std::max(w, equalities.widthAt(i));
    }
    return w ? w : 64u;
  };
  auto syncBottom = [&]() -> bool {
    if (memory.isBottom() || equalities.isBottom()) {
      memory.setBottom(true);
      equalities.setBottom(true);
      return true;
    }
    return false;
  };

  // 1) Algorithm 1 (EUF): v1 = mm[e1], v2 = mm[e2], E ⊑ {e1 = e2} ==> v1 = v2.
  for (const auto &left : memory.constraints()) {
    for (const auto &right : memory.constraints()) {
      if (left.value == right.value || left.bitWidth != right.bitWidth)
        continue;
      const unsigned addrW = addressWidthOf(left.address, right.address);
      if (eqDomain.impliesEqual(equalities, left.address, right.address,
                                addrW)) {
        equalities.addEquality(
            bitvector_detail::equalityForValues(left.value, right.value),
            left.bitWidth);
        if (syncBottom())
          return;
      }
    }
  }

  // 2) Functional store consistency: any two coexisting stores at equal
  // addresses (e.g., after meet) must agree on their stored values, and any
  // load from an address equal to a live store reads the stored affine value.
  for (std::size_t i = 0; i < memory.stores().size(); ++i) {
    for (std::size_t j = i + 1; j < memory.stores().size(); ++j) {
      const auto &s1 = memory.stores()[i];
      const auto &s2 = memory.stores()[j];
      if (s1.bitWidth != s2.bitWidth || !s1.bitWidth)
        continue;
      const unsigned addrW = addressWidthOf(s1.address, s2.address);
      if (eqDomain.impliesEqual(equalities, s1.address, s2.address, addrW)) {
        LinearExpression eq = s1.value;
        eq.add(s2.value, -1);
        equalities.addEquality(std::move(eq), s1.bitWidth);
        if (syncBottom())
          return;
      }
    }
  }
  for (const auto &view : memory.constraints()) {
    for (const auto &store : memory.stores()) {
      if (view.bitWidth != store.bitWidth || !view.bitWidth)
        continue;
      const unsigned addrW = addressWidthOf(view.address, store.address);
      if (eqDomain.impliesEqual(equalities, view.address, store.address,
                                addrW)) {
        LinearExpression eq = bitvector_detail::valueExpression(view.value);
        eq.add(store.value, -1);
        equalities.addEquality(std::move(eq), view.bitWidth);
        if (syncBottom())
          return;
      }
    }
  }

  // 3) Endian-aware byte-overlap constant propagation (TR-1789 Example 6).
  struct KnownByte {
    LinearExpression address;
    uint8_t value = 0;
  };
  std::vector<KnownByte> known;

  // Read back existing byte facts already attached to `memory`.
  for (const auto &fact : memory.byteFacts()) {
    LinearExpression addr = fact.base;
    addr.constant = addr.constant + fact.offset;
    known.push_back({std::move(addr), fact.value});
  }

  auto pushWordBytes = [&](const LinearExpression &wordAddr, uint64_t raw,
                           unsigned bitWidth) {
    if (bitWidth == 0 || bitWidth % 8 != 0 || bitWidth > 64)
      return;
    const unsigned bytes = bitWidth / 8;
    for (unsigned byte = 0; byte < bytes; ++byte) {
      const unsigned shift = endianness == BitVectorMemoryEndianness::Little
                                 ? byte * 8
                                 : (bytes - byte - 1) * 8;
      LinearExpression byteAddr = wordAddr;
      byteAddr.constant = byteAddr.constant + static_cast<int64_t>(byte);
      known.push_back(
          {std::move(byteAddr), static_cast<uint8_t>((raw >> shift) & 0xffu)});
    }
  };

  for (const auto &view : memory.constraints()) {
    auto value = eqDomain.constantValue(equalities, view.value, view.bitWidth);
    if (value)
      pushWordBytes(view.address, *value, view.bitWidth);
  }
  for (const auto &store : memory.stores()) {
    auto value =
        eqDomain.evaluateConstant(equalities, store.value, store.bitWidth);
    if (value)
      pushWordBytes(store.address, *value, store.bitWidth);
  }

  // Check pairwise byte consistency using full affine address equality in E.
  for (std::size_t i = 0; i < known.size(); ++i) {
    for (std::size_t j = i + 1; j < known.size(); ++j) {
      if (known[i].value == known[j].value)
        continue;
      const unsigned addrW = addressWidthOf(known[i].address, known[j].address);
      if (eqDomain.impliesEqual(equalities, known[i].address, known[j].address,
                                addrW)) {
        memory.setBottom(true);
        equalities.setBottom(true);
        return;
      }
    }
  }

  for (const auto &byte : known) {
    if (auto split = bitvector_detail::splitBaseOffset(byte.address)) {
      memory.addByteFact({split->base, split->offset, byte.value});
      if (syncBottom())
        return;
    }
  }

  // Reconstruct overlapping views (full word or little-endian low-byte prefix).
  for (const auto &view : memory.constraints()) {
    if (view.bitWidth == 0 || view.bitWidth % 8 != 0 || view.bitWidth > 64)
      continue;
    const unsigned bytes = view.bitWidth / 8;
    uint64_t raw = 0;
    bool complete = true;
    for (unsigned byte = 0; byte < bytes; ++byte) {
      LinearExpression byteAddr = view.address;
      byteAddr.constant = byteAddr.constant + static_cast<int64_t>(byte);
      std::optional<uint8_t> found;
      for (const auto &candidate : known) {
        const unsigned addrW = addressWidthOf(candidate.address, byteAddr);
        if (!eqDomain.impliesEqual(equalities, candidate.address, byteAddr,
                                   addrW))
          continue;
        if (found && *found != candidate.value) {
          memory.setBottom(true);
          equalities.setBottom(true);
          return;
        }
        found = candidate.value;
      }
      if (!found) {
        complete = false;
        break;
      }
      const unsigned shift = endianness == BitVectorMemoryEndianness::Little
                                 ? byte * 8
                                 : (bytes - byte - 1) * 8;
      raw |= static_cast<uint64_t>(*found) << shift;
    }
    if (complete) {
      LinearExpression equality = bitvector_detail::valueExpression(view.value);
      equality.constant = equality.constant - Integer::unsignedValue(raw);
      equalities.addEquality(std::move(equality), view.bitWidth);
      if (syncBottom())
        return;
    } else {
      // Partial low-byte prefix reconstruction (low bytes at offset 0..k-1
      // for Little-Endian, or offset (bytes-1)..(bytes-k) for Big-Endian).
      uint64_t prefix = 0;
      unsigned knownBytes = 0;
      for (; knownBytes < bytes; ++knownBytes) {
        const unsigned byteIdx =
            endianness == BitVectorMemoryEndianness::Little
                ? knownBytes
                : (bytes - 1 - knownBytes);
        LinearExpression byteAddr = view.address;
        byteAddr.constant =
            byteAddr.constant + static_cast<int64_t>(byteIdx);
        std::optional<uint8_t> found;
        for (const auto &candidate : known) {
          const unsigned addrW = addressWidthOf(candidate.address, byteAddr);
          if (!eqDomain.impliesEqual(equalities, candidate.address, byteAddr,
                                     addrW))
            continue;
          if (found && *found != candidate.value) {
            memory.setBottom(true);
            equalities.setBottom(true);
            return;
          }
          found = candidate.value;
        }
        if (!found)
          break;
        prefix |= static_cast<uint64_t>(*found) << (knownBytes * 8);
      }
      if (knownBytes != 0) {
        LinearExpression partial =
            bitvector_detail::valueExpression(view.value);
        partial.constant = partial.constant - Integer::unsignedValue(prefix);
        equalities.addEquality(std::move(partial), knownBytes * 8);
        if (syncBottom())
          return;
      }
    }
  }
}

/// BVME = V[M, U, C_m, C_E] (TR-1789 Defn. 6).
class BitVectorMemoryEqualityDomain final
    : public ViewProductDomain<BitVectorMemoryDomain, BitVectorEqualityDomain> {
  using Parent =
      ViewProductDomain<BitVectorMemoryDomain, BitVectorEqualityDomain>;

public:
  using State = typename Parent::State;
  using LeftState = typename Parent::LeftState;
  using RightState = typename Parent::RightState;
  using Reducer = typename Parent::Reducer;
  explicit BitVectorMemoryEqualityDomain(
      BitVectorMemoryEndianness endianness = BitVectorMemoryEndianness::Little)
      : Parent(BitVectorMemoryDomain(endianness), BitVectorEqualityDomain(),
               reducer(endianness)),
        endianness_(endianness) {}
  BitVectorMemoryEndianness endianness() const { return endianness_; }

  /// Introduce a fresh memory view-variable `u in U` with view-constraint
  /// `u = mm[address]` (width `bitWidth`) enforced in `M|_Cm`.
  const llvm::Value *addMemoryView(const std::string &name, llvm::Type *ty,
                                   LinearExpression address) {
    if (!ty || !ty->isIntegerTy())
      return nullptr;
    const llvm::Value *u = this->viewPool()->createFresh(name, ty);
    addMemoryViewForVar(u, std::move(address), ty->getIntegerBitWidth());
    return u;
  }

  /// Register an existing variable `u in U` with view-constraint
  /// `u = mm[address]` in `M|_Cm`.
  void addMemoryViewForVar(const llvm::Value *viewVar, LinearExpression address,
                           unsigned bitWidth) {
    if (!viewVar || !bitWidth)
      return;
    BitVectorMemoryState cm;
    cm.addConstraint({viewVar, std::move(address), bitWidth});
    this->addViewConstraint(cm, viewVar);
  }

  static Reducer reducer(BitVectorMemoryEndianness endianness) {
    return [endianness](LeftState &memory, RightState &equalities) {
      reduceBitVectorMemoryEquality(memory, equalities, endianness);
    };
  }

private:
  BitVectorMemoryEndianness endianness_;
};

using BVME = BitVectorMemoryEqualityDomain;

} // namespace plasma
} // namespace lotus
