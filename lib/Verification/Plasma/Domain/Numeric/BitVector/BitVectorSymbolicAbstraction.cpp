//===-- Verification/Plasma/Domain/Numeric/BitVector/BitVectorSymbolicAbstraction.cpp -===//
//
// Z3-backed symbolic concretization (gamma-hat) and best symbolic abstraction
// (alpha-hat) for TR-1789 domains M, E, I, BVME, BVI, BVMI.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorSymbolicAbstraction.h"

#include "llvm/IR/Constants.h"

#include <sstream>

namespace lotus {
namespace plasma {

namespace {

uint64_t evalModelBV(const z3::model &model, const z3::expr &var,
                     unsigned width) {
  z3::expr val = model.eval(var, /*model_completion=*/true);
  uint64_t out = 0;
  if (val.is_numeral_u64(out))
    return out & bitvector_detail::bitMask(width);
  std::string s = val.get_decimal_string(0);
  uint64_t parsed = 0;
  for (char ch : s) {
    if (ch >= '0' && ch <= '9')
      parsed = parsed * 10u + static_cast<uint64_t>(ch - '0');
  }
  return parsed & bitvector_detail::bitMask(width);
}

z3::expr coerceBVWidth(z3::context &ctx, const z3::expr &expr, unsigned width) {
  const unsigned cur = expr.get_sort().bv_size();
  if (cur == width)
    return expr;
  if (cur < width)
    return z3::zext(expr, width - cur);
  return expr.extract(width - 1, 0);
}

} // namespace

BitVectorSymbolicContext::BitVectorSymbolicContext(z3::context &ctx,
                                                   unsigned addressBitWidth,
                                                   const std::string &memName)
    : ctx_(ctx), addressBitWidth_(addressBitWidth ? addressBitWidth : 32),
      memory_(ctx.constant(
          memName.c_str(),
          ctx.array_sort(ctx.bv_sort(addressBitWidth_), ctx.bv_sort(8)))) {}

void BitVectorSymbolicContext::bind(const llvm::Value *v,
                                    const z3::expr &expr) {
  if (!v)
    return;
  vars_.insert_or_assign(v, expr);
}

z3::expr BitVectorSymbolicContext::exprFor(const llvm::Value *v,
                                           unsigned fallbackWidth) {
  unsigned width = fallbackWidth;
  if (v && v->getType()->isIntegerTy())
    width = v->getType()->getIntegerBitWidth();
  else if (v && v->getType()->isPointerTy())
    width = addressBitWidth_;
  if (!width || width > 64)
    width = addressBitWidth_;

  if (const auto *ci = llvm::dyn_cast_or_null<llvm::ConstantInt>(v)) {
    const uint64_t raw =
        ci->getValue().zextOrTrunc(width).getZExtValue() &
        bitvector_detail::bitMask(width);
    return ctx_.bv_val(raw, width);
  }
  if (const auto *cpn = llvm::dyn_cast_or_null<llvm::ConstantPointerNull>(v)) {
    if (cpn->getType()->getPointerAddressSpace() == 0)
      return ctx_.bv_val(uint64_t{0}, width);
  }
  auto it = vars_.find(v);
  if (it != vars_.end())
    return it->second;

  const unsigned id = nextFreshId_++;
  std::string name;
  if (v && v->hasName())
    name = v->getName().str() + "_" + std::to_string(id);
  else
    name = "bv_" + std::to_string(id);
  z3::expr sym = ctx_.bv_const(name.c_str(), width);
  vars_.emplace(v, sym);
  return sym;
}

z3::expr BitVectorSymbolicContext::encodeLinear(const LinearExpression &expr,
                                                unsigned width) {
  const uint64_t mask = bitvector_detail::bitMask(width);
  const uint64_t c = expr.constant.bits(width).getZExtValue() & mask;
  z3::expr acc = ctx_.bv_val(c, width);
  for (const auto &term : expr.terms) {
    const uint64_t coeff = term.second.bits(width).getZExtValue() & mask;
    if (coeff == 0)
      continue;
    z3::expr varExpr = coerceBVWidth(ctx_, exprFor(term.first, width), width);
    z3::expr scaled =
        coeff == 1 ? varExpr : (ctx_.bv_val(coeff, width) * varExpr);
    acc = acc + scaled;
  }
  return acc;
}

z3::expr BitVectorSymbolicContext::readMemory(
    const z3::expr &mem, const z3::expr &addrExpr, unsigned bitWidth,
    BitVectorMemoryEndianness endianness) const {
  const z3::expr addr = coerceBVWidth(ctx_, addrExpr, addressBitWidth_);
  if (bitWidth <= 8) {
    z3::expr b0 = z3::select(mem, addr);
    return bitWidth == 8 ? b0 : b0.extract(bitWidth - 1, 0);
  }
  const unsigned bytes = (bitWidth + 7) / 8;
  // Build from most-significant byte down to least-significant byte.
  auto byteAt = [&](unsigned offset) {
    return offset == 0
               ? z3::select(mem, addr)
               : z3::select(mem, addr + ctx_.bv_val(offset, addressBitWidth_));
  };
  z3::expr word = (endianness == BitVectorMemoryEndianness::Little)
                      ? byteAt(bytes - 1)
                      : byteAt(0);
  for (unsigned i = 1; i < bytes; ++i) {
    const unsigned offset = (endianness == BitVectorMemoryEndianness::Little)
                                ? (bytes - 1 - i)
                                : i;
    word = z3::concat(word, byteAt(offset));
  }
  return (bytes * 8 == bitWidth) ? word : word.extract(bitWidth - 1, 0);
}

z3::expr BitVectorSymbolicContext::writeMemory(
    const z3::expr &mem, const z3::expr &addrExpr, const z3::expr &valExpr,
    unsigned bitWidth, BitVectorMemoryEndianness endianness) const {
  const z3::expr addr = coerceBVWidth(ctx_, addrExpr, addressBitWidth_);
  const z3::expr val = coerceBVWidth(ctx_, valExpr, bitWidth);
  if (bitWidth <= 8) {
    z3::expr byteVal =
        bitWidth == 8 ? val : z3::zext(val, 8 - bitWidth);
    return z3::store(mem, addr, byteVal);
  }
  const unsigned bytes = (bitWidth + 7) / 8;
  z3::expr cur = mem;
  for (unsigned byte = 0; byte < bytes; ++byte) {
    const unsigned shiftBits = (endianness == BitVectorMemoryEndianness::Little)
                                   ? (byte * 8)
                                   : ((bytes - 1 - byte) * 8);
    const unsigned hi = std::min(bitWidth - 1, shiftBits + 7);
    z3::expr slice = val.extract(hi, shiftBits);
    if (hi - shiftBits + 1 < 8)
      slice = z3::zext(slice, 8 - (hi - shiftBits + 1));
    z3::expr byteAddr =
        byte == 0 ? addr : (addr + ctx_.bv_val(byte, addressBitWidth_));
    cur = z3::store(cur, byteAddr, slice);
  }
  return cur;
}

//===----------------------------------------------------------------------===//
// Symbolic Concretization (gamma-hat)
//===----------------------------------------------------------------------===//

z3::expr
BitVectorSymbolicAbstraction::gammaHatE(BitVectorSymbolicContext &sctx,
                                        const BitVectorEqualityState &state) {
  z3::context &ctx = sctx.z3();
  if (state.isBottom())
    return ctx.bool_val(false);
  z3::expr_vector conj(ctx);
  for (std::size_t i = 0; i < state.equalities().size(); ++i) {
    const unsigned w = state.widthAt(i);
    if (!w || w > 64)
      continue;
    z3::expr lhs = sctx.encodeLinear(state.equalities()[i].expression, w);
    conj.push_back(lhs == ctx.bv_val(0, w));
  }
  return conj.empty() ? ctx.bool_val(true) : z3::mk_and(conj);
}

z3::expr
BitVectorSymbolicAbstraction::gammaHatI(BitVectorSymbolicContext &sctx,
                                        const BitVectorIntervalState &state) {
  z3::context &ctx = sctx.z3();
  if (state.isBottom())
    return ctx.bool_val(false);
  z3::expr_vector conj(ctx);
  for (const auto &entry : state.ranges()) {
    const llvm::Value *v = entry.first;
    const llvm::ConstantRange &range = entry.second;
    if (range.isEmptySet())
      return ctx.bool_val(false);
    if (range.isFullSet())
      continue;
    const unsigned w = range.getBitWidth();
    z3::expr var = coerceBVWidth(ctx, sctx.exprFor(v, w), w);
    if (range.isSingleElement()) {
      conj.push_back(var == ctx.bv_val(range.getSingleElement()->getZExtValue(),
                                       w));
      continue;
    }
    const uint64_t lo = range.getLower().getZExtValue();
    const uint64_t hiIncl = (range.getUpper() - 1).getZExtValue();
    if (!range.isWrappedSet()) {
      conj.push_back(z3::ule(ctx.bv_val(lo, w), var) &&
                     z3::ule(var, ctx.bv_val(hiIncl, w)));
    } else {
      conj.push_back(z3::ule(ctx.bv_val(lo, w), var) ||
                     z3::ule(var, ctx.bv_val(hiIncl, w)));
    }
  }
  return conj.empty() ? ctx.bool_val(true) : z3::mk_and(conj);
}

z3::expr BitVectorSymbolicAbstraction::gammaHatM(
    BitVectorSymbolicContext &sctx, const BitVectorMemoryState &state,
    BitVectorMemoryEndianness endianness) {
  z3::context &ctx = sctx.z3();
  if (state.isBottom())
    return ctx.bool_val(false);
  z3::expr_vector conj(ctx);
  const unsigned addrW = sctx.addressBitWidth();
  for (const auto &c : state.constraints()) {
    if (!c.value || !c.bitWidth || c.bitWidth > 64)
      continue;
    z3::expr v = coerceBVWidth(ctx, sctx.exprFor(c.value, c.bitWidth), c.bitWidth);
    z3::expr addr = sctx.encodeLinear(c.address, addrW);
    conj.push_back(v == sctx.readMemory(sctx.memoryArray(), addr, c.bitWidth,
                                        endianness));
  }
  for (const auto &s : state.stores()) {
    if (!s.bitWidth || s.bitWidth > 64)
      continue;
    z3::expr addr = sctx.encodeLinear(s.address, addrW);
    z3::expr val = sctx.encodeLinear(s.value, s.bitWidth);
    conj.push_back(sctx.readMemory(sctx.memoryArray(), addr, s.bitWidth,
                                   endianness) == val);
  }
  for (const auto &bf : state.byteFacts()) {
    LinearExpression addrExpr = bf.base;
    addrExpr.constant = addrExpr.constant + bf.offset;
    z3::expr addr = sctx.encodeLinear(addrExpr, addrW);
    conj.push_back(z3::select(sctx.memoryArray(), addr) ==
                   ctx.bv_val(bf.value, 8));
  }
  return conj.empty() ? ctx.bool_val(true) : z3::mk_and(conj);
}

z3::expr BitVectorSymbolicAbstraction::gammaHatBVME(
    BitVectorSymbolicContext &sctx,
    const BitVectorMemoryEqualityDomain::State &state,
    BitVectorMemoryEndianness endianness) {
  return gammaHatM(sctx, state.first, endianness) &&
         gammaHatE(sctx, state.second);
}

z3::expr BitVectorSymbolicAbstraction::gammaHatBVI(
    BitVectorSymbolicContext &sctx,
    const BitVectorInequalityDomain::State &state) {
  return gammaHatE(sctx, state.first) && gammaHatI(sctx, state.second);
}

z3::expr BitVectorSymbolicAbstraction::gammaHatBVMI(
    BitVectorSymbolicContext &sctx,
    const BitVectorMemoryInequalityDomain::State &state,
    BitVectorMemoryEndianness endianness) {
  return gammaHatBVME(sctx, state.first, endianness) &&
         gammaHatI(sctx, state.second);
}

//===----------------------------------------------------------------------===//
// Best Symbolic Abstraction (alpha-hat)
//===----------------------------------------------------------------------===//

BitVectorEqualityState BitVectorSymbolicAbstraction::alphaHatE(
    BitVectorSymbolicContext &sctx, const z3::expr &formula,
    const std::vector<const llvm::Value *> &vocab, unsigned width) {
  BitVectorEqualityDomain eqDomain;
  if (!width || width > 64)
    return eqDomain.top();

  z3::context &ctx = sctx.z3();
  z3::solver solver(ctx);
  solver.add(formula);

  BitVectorEqualityState current = eqDomain.bottom();
  const std::size_t maxSteps =
      static_cast<std::size_t>(width) * (vocab.size() + 1) + 4;

  for (std::size_t step = 0; step < maxSteps; ++step) {
    solver.push();
    if (!current.isBottom())
      solver.add(!gammaHatE(sctx, current));
    const z3::check_result res = solver.check();
    if (res == z3::unsat) {
      solver.pop();
      return current;
    }
    if (res != z3::sat) {
      solver.pop();
      return eqDomain.top();
    }
    const z3::model model = solver.get_model();
    solver.pop();

    BitVectorEqualityState point;
    for (const llvm::Value *v : vocab) {
      if (!v || llvm::isa<llvm::Constant>(v))
        continue;
      z3::expr varExpr = coerceBVWidth(ctx, sctx.exprFor(v, width), width);
      const uint64_t val = evalModelBV(model, varExpr, width);
      LinearExpression eq = bitvector_detail::valueExpression(v);
      eq.constant = eq.constant - Integer::unsignedValue(val);
      point.addEquality(std::move(eq), width);
    }
    current = eqDomain.join(current, point);
    if (eqDomain.isTop(current))
      return current;
  }
  return eqDomain.top();
}

BitVectorIntervalState BitVectorSymbolicAbstraction::alphaHatI(
    BitVectorSymbolicContext &sctx, const z3::expr &formula,
    const std::vector<const llvm::Value *> &vocab) {
  BitVectorIntervalDomain ivDomain;
  z3::context &ctx = sctx.z3();
  z3::solver solver(ctx);
  solver.add(formula);
  const z3::check_result init = solver.check();
  if (init == z3::unsat)
    return ivDomain.bottom();
  if (init != z3::sat)
    return ivDomain.top();

  const z3::model seedModel = solver.get_model();
  BitVectorIntervalState out = ivDomain.top();

  for (const llvm::Value *v : vocab) {
    if (!v || llvm::isa<llvm::Constant>(v) || !v->getType()->isIntegerTy())
      continue;
    const unsigned w = v->getType()->getIntegerBitWidth();
    if (!w || w > 64)
      continue;
    const uint64_t maxU = bitvector_detail::bitMask(w);
    z3::expr var = coerceBVWidth(ctx, sctx.exprFor(v, w), w);
    const uint64_t witness = evalModelBV(seedModel, var, w);

    auto canBeIn = [&](uint64_t lo, uint64_t hi) -> bool {
      solver.push();
      solver.add(z3::ule(ctx.bv_val(lo, w), var) &&
                 z3::ule(var, ctx.bv_val(hi, w)));
      const z3::check_result r = solver.check();
      solver.pop();
      return r != z3::unsat;
    };

    // Binary search for exact unsigned minimum in [0, witness].
    uint64_t minLo = 0, minHi = witness;
    while (minLo < minHi) {
      const uint64_t mid = minLo + (minHi - minLo) / 2;
      if (canBeIn(minLo, mid))
        minHi = mid;
      else
        minLo = mid + 1;
    }
    const uint64_t exactMin = minLo;

    // Binary search for exact unsigned maximum in [witness, maxU].
    // Overflow-free upper midpoint: since maxLo < maxHi, maxHi - maxLo >= 1.
    uint64_t maxLo = witness, maxHi = maxU;
    while (maxLo < maxHi) {
      const uint64_t mid = maxLo + 1 + (maxHi - maxLo - 1) / 2;
      if (canBeIn(mid, maxHi))
        maxLo = mid;
      else
        maxHi = mid - 1;
    }
    const uint64_t exactMax = maxLo;

    if (exactMin == 0 && exactMax == maxU)
      continue;
    const llvm::ConstantRange range = llvm::ConstantRange::getNonEmpty(
        llvm::APInt(w, exactMin),
        exactMax == maxU ? llvm::APInt::getNullValue(w)
                         : llvm::APInt(w, exactMax + 1));
    out.setRange(v, range);
  }
  return out;
}

BitVectorMemoryState BitVectorSymbolicAbstraction::alphaHatM(
    BitVectorSymbolicContext &sctx, const z3::expr &formula,
    const std::vector<BitVectorMemoryConstraint> &candidates,
    BitVectorMemoryEndianness endianness) {
  BitVectorMemoryDomain memDomain(endianness);
  z3::context &ctx = sctx.z3();
  z3::solver solver(ctx);
  solver.add(formula);
  const z3::check_result init = solver.check();
  if (init == z3::unsat)
    return memDomain.bottom();
  if (init != z3::sat)
    return memDomain.top();

  BitVectorMemoryState out = memDomain.top();
  const unsigned addrW = sctx.addressBitWidth();
  for (const auto &c : candidates) {
    if (!c.value || !c.bitWidth || c.bitWidth > 64)
      continue;
    z3::expr v =
        coerceBVWidth(ctx, sctx.exprFor(c.value, c.bitWidth), c.bitWidth);
    z3::expr addr = sctx.encodeLinear(c.address, addrW);
    z3::expr memVal =
        sctx.readMemory(sctx.memoryArray(), addr, c.bitWidth, endianness);
    solver.push();
    solver.add(v != memVal);
    if (solver.check() == z3::unsat)
      out.addConstraint(c);
    solver.pop();
  }
  return out;
}

BitVectorMemoryEqualityDomain::State
BitVectorSymbolicAbstraction::alphaHatBVME(
    BitVectorSymbolicContext &sctx, const z3::expr &formula,
    const std::vector<const llvm::Value *> &eqVocab, unsigned eqWidth,
    const std::vector<BitVectorMemoryConstraint> &viewConstraints,
    BitVectorMemoryEndianness endianness) {
  BitVectorMemoryState cm;
  for (const auto &c : viewConstraints)
    cm.addConstraint(c);
  const z3::expr aug = formula && gammaHatM(sctx, cm, endianness);
  BitVectorMemoryState mem = alphaHatM(sctx, aug, viewConstraints, endianness);
  BitVectorEqualityState eq = alphaHatE(sctx, aug, eqVocab, eqWidth);
  BitVectorMemoryEqualityDomain dom(endianness);
  return dom.reduce({std::move(mem), std::move(eq)});
}

BitVectorInequalityDomain::State BitVectorSymbolicAbstraction::alphaHatBVI(
    BitVectorSymbolicContext &sctx, const z3::expr &formula,
    const std::vector<const llvm::Value *> &eqVocab, unsigned eqWidth,
    const std::vector<const llvm::Value *> &intervalVocab,
    const BitVectorEqualityState &viewConstraints) {
  const z3::expr aug =
      viewConstraints.equalities().empty() && !viewConstraints.isBottom()
          ? formula
          : (formula && gammaHatE(sctx, viewConstraints));
  BitVectorEqualityState eq = alphaHatE(sctx, aug, eqVocab, eqWidth);
  BitVectorIntervalState iv = alphaHatI(sctx, aug, intervalVocab);
  BitVectorInequalityDomain dom;
  return dom.reduce({std::move(eq), std::move(iv)});
}

BitVectorMemoryInequalityDomain::State
BitVectorSymbolicAbstraction::alphaHatBVMI(
    BitVectorSymbolicContext &sctx, const z3::expr &formula,
    const std::vector<const llvm::Value *> &eqVocab, unsigned eqWidth,
    const std::vector<const llvm::Value *> &intervalVocab,
    const std::vector<BitVectorMemoryConstraint> &memoryViews,
    const BitVectorEqualityState &affineViews,
    BitVectorMemoryEndianness endianness) {
  BitVectorMemoryState cm;
  for (const auto &c : memoryViews)
    cm.addConstraint(c);
  z3::expr aug = formula && gammaHatM(sctx, cm, endianness);
  if (affineViews.isBottom() || !affineViews.equalities().empty())
    aug = aug && gammaHatE(sctx, affineViews);
  auto bvme =
      alphaHatBVME(sctx, aug, eqVocab, eqWidth, memoryViews, endianness);
  auto iv = alphaHatI(sctx, aug, intervalVocab);
  BitVectorMemoryInequalityDomain dom(endianness);
  return dom.reduce({std::move(bvme), std::move(iv)});
}

BitVectorMemoryEqualityDomain::State
BitVectorSymbolicAbstraction::semanticReduceBVME(
    BitVectorSymbolicContext &sctx,
    const BitVectorMemoryEqualityDomain::State &state,
    const std::vector<const llvm::Value *> &eqVocab, unsigned eqWidth,
    BitVectorMemoryEndianness endianness) {
  if (state.first.isBottom() || state.second.isBottom()) {
    BitVectorMemoryEqualityDomain dom(endianness);
    return dom.bottom();
  }
  const z3::expr psi = gammaHatBVME(sctx, state, endianness);
  auto reduced = alphaHatBVME(sctx, psi, eqVocab, eqWidth,
                              state.first.constraints(), endianness);
  if (reduced.first.isBottom() || reduced.second.isBottom())
    return reduced;
  // Preserve stores and byte facts entailed by `psi` (since `alphaHatM` only
  // probes view constraints `v = mm[e]`).
  z3::context &ctx = sctx.z3();
  z3::solver solver(ctx);
  solver.add(psi);
  const unsigned addrW = sctx.addressBitWidth();
  for (const auto &s : state.first.stores()) {
    if (!s.bitWidth || s.bitWidth > 64)
      continue;
    z3::expr addr = sctx.encodeLinear(s.address, addrW);
    z3::expr val = sctx.encodeLinear(s.value, s.bitWidth);
    solver.push();
    solver.add(sctx.readMemory(sctx.memoryArray(), addr, s.bitWidth,
                               endianness) != val);
    if (solver.check() == z3::unsat)
      reduced.first.addStore(s);
    solver.pop();
  }
  for (const auto &bf : state.first.byteFacts()) {
    LinearExpression addrExpr = bf.base;
    addrExpr.constant = addrExpr.constant + bf.offset;
    z3::expr addr = sctx.encodeLinear(addrExpr, addrW);
    solver.push();
    solver.add(z3::select(sctx.memoryArray(), addr) != ctx.bv_val(bf.value, 8));
    if (solver.check() == z3::unsat)
      reduced.first.addByteFact(bf);
    solver.pop();
  }
  BitVectorMemoryEqualityDomain dom(endianness);
  return dom.reduce(std::move(reduced));
}

BitVectorInequalityDomain::State
BitVectorSymbolicAbstraction::semanticReduceBVI(
    BitVectorSymbolicContext &sctx,
    const BitVectorInequalityDomain::State &state,
    const std::vector<const llvm::Value *> &eqVocab, unsigned eqWidth,
    const std::vector<const llvm::Value *> &intervalVocab) {
  if (state.first.isBottom() || state.second.isBottom())
    return BitVectorInequalityDomain().bottom();
  const z3::expr psi = gammaHatBVI(sctx, state);
  return alphaHatBVI(sctx, psi, eqVocab, eqWidth, intervalVocab);
}

BitVectorMemoryInequalityDomain::State
BitVectorSymbolicAbstraction::semanticReduceBVMI(
    BitVectorSymbolicContext &sctx,
    const BitVectorMemoryInequalityDomain::State &state,
    const std::vector<const llvm::Value *> &eqVocab, unsigned eqWidth,
    const std::vector<const llvm::Value *> &intervalVocab,
    BitVectorMemoryEndianness endianness) {
  if (state.first.first.isBottom() || state.first.second.isBottom() ||
      state.second.isBottom()) {
    BitVectorMemoryInequalityDomain dom(endianness);
    return dom.bottom();
  }
  const z3::expr psi = gammaHatBVMI(sctx, state, endianness);
  auto bvme = semanticReduceBVME(sctx, state.first, eqVocab, eqWidth,
                                 endianness);
  if (bvme.first.isBottom() || bvme.second.isBottom()) {
    BitVectorMemoryInequalityDomain dom(endianness);
    return dom.bottom();
  }
  // Refine `bvme` with `psi` (incorporating interval information from `I`) while
  // preserving entailed stores and byte facts.
  BitVectorEqualityState eq = alphaHatE(sctx, psi, eqVocab, eqWidth);
  BitVectorIntervalState iv = alphaHatI(sctx, psi, intervalVocab);
  bvme.second = BitVectorEqualityDomain().meet(bvme.second, eq);
  BitVectorMemoryInequalityDomain dom(endianness);
  return dom.reduce({std::move(bvme), std::move(iv)});
}

} // namespace plasma
} // namespace lotus
