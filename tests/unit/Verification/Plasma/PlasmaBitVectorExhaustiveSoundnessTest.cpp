//===-- PlasmaBitVectorExhaustiveSoundnessTest.cpp --------------------------===//
//
// Exhaustive 4-bit, i1, and randomized differential soundness & canonicality
// tests for Plasma's BitVector abstract domains (TR-1789 & VMCAI'17).
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorDetail.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorEqualityDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorInequalityDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorIntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorMemoryDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorReinterpretation.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorSmithNormalForm.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorSoundDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorSoundFiniteDisjunctiveDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorSymbolicAbstraction.h"
#include "Verification/Plasma/Domain/Numeric/IntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/OctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/PackedOctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/PackedZoneDomain.h"
#include "Verification/Plasma/Domain/Numeric/ZoneDomain.h"

#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <random>
#include <set>
#include <vector>

using namespace lotus::plasma;

namespace {

int64_t signExtendSmall(uint64_t raw, unsigned width) {
  const uint64_t mask = (uint64_t{1} << width) - 1;
  uint64_t v = raw & mask;
  if (width == 1)
    return v ? 1 : 0; // Plasma i1 carrier is {0, 1}.
  const uint64_t signBit = uint64_t{1} << (width - 1);
  if (v & signBit)
    return static_cast<int64_t>(v) - static_cast<int64_t>(uint64_t{1} << width);
  return static_cast<int64_t>(v);
}

int64_t trueSignedSmall(uint64_t raw, unsigned width) {
  const uint64_t mask = (uint64_t{1} << width) - 1;
  uint64_t v = raw & mask;
  const uint64_t signBit = uint64_t{1} << (width - 1);
  if (v & signBit)
    return static_cast<int64_t>(v) - static_cast<int64_t>(uint64_t{1} << width);
  return static_cast<int64_t>(v);
}

bool evalConcreteICmp(llvm::CmpInst::Predicate pred, uint64_t a, uint64_t b,
                      unsigned width) {
  const uint64_t mask = (uint64_t{1} << width) - 1;
  a &= mask;
  b &= mask;
  const int64_t sa = trueSignedSmall(a, width);
  const int64_t sb = trueSignedSmall(b, width);
  switch (pred) {
  case llvm::CmpInst::ICMP_EQ:
    return a == b;
  case llvm::CmpInst::ICMP_NE:
    return a != b;
  case llvm::CmpInst::ICMP_ULT:
    return a < b;
  case llvm::CmpInst::ICMP_ULE:
    return a <= b;
  case llvm::CmpInst::ICMP_UGT:
    return a > b;
  case llvm::CmpInst::ICMP_UGE:
    return a >= b;
  case llvm::CmpInst::ICMP_SLT:
    return sa < sb;
  case llvm::CmpInst::ICMP_SLE:
    return sa <= sb;
  case llvm::CmpInst::ICMP_SGT:
    return sa > sb;
  case llvm::CmpInst::ICMP_SGE:
    return sa >= sb;
  default:
    return false;
  }
}

bool intervalContains(const Interval &iv, int64_t v) {
  if (iv.isBottom())
    return false;
  if (iv.lo && v < *iv.lo)
    return false;
  if (iv.hi && v > *iv.hi)
    return false;
  return true;
}

std::vector<std::array<uint64_t, 3>>
bruteForceSolutions3(const ModularEquationSystem &sys, unsigned width) {
  const uint64_t mod = uint64_t{1} << width;
  const uint64_t mask = mod - 1;
  std::vector<std::array<uint64_t, 3>> sols;
  for (uint64_t x0 = 0; x0 < mod; ++x0) {
    for (uint64_t x1 = 0; x1 < mod; ++x1) {
      for (uint64_t x2 = 0; x2 < mod; ++x2) {
        bool ok = true;
        for (std::size_t r = 0; r < sys.coefficients.size(); ++r) {
          uint64_t sum = r < sys.constants.size() ? sys.constants[r] : 0;
          const auto &row = sys.coefficients[r];
          if (row.size() > 0)
            sum += row[0] * x0;
          if (row.size() > 1)
            sum += row[1] * x1;
          if (row.size() > 2)
            sum += row[2] * x2;
          if ((sum & mask) != 0) {
            ok = false;
            break;
          }
        }
        if (ok)
          sols.push_back({x0, x1, x2});
      }
    }
  }
  return sols;
}

} // namespace

TEST(PlasmaBitVectorExhaustiveSoundness,
     HowellCanonicalityCounterexampleAndRaggedRows) {
  // Pass-4 canonicality counterexample over Z/16:
  //   R0 = [1, 3, 0 | 5]
  //   R1 = [0, 2, 1 | 6]
  //   R2 = [0, 0, 2 | 4]
  // Consistent (e.g., x2 = 6, x1 = 2, x0 = 5: 5+6+5=16, 4+6+6=16, 12+4=16).
  // Left-to-right back-reduction must reduce col 1 using R1 (giving [1,1,-1])
  // and THEN col 2 using R2 (giving [1,1,1]), matching any row permutation or
  // unimodular row combination identically.
  ModularEquationSystem sys;
  sys.width = 4;
  sys.coefficients = {{1, 3, 0}, {0, 2, 1}, {0, 0, 2}};
  sys.constants = {5, 6, 4};

  ModularHowellResult h1 = ModularHowellForm::compute(sys);
  ASSERT_TRUE(h1.consistent);
  ASSERT_EQ(h1.normalForm.coefficients.size(), 3u);
  EXPECT_EQ(h1.normalForm.coefficients[0], (std::vector<uint64_t>{1, 1, 1}));
  EXPECT_EQ(h1.normalForm.coefficients[1], (std::vector<uint64_t>{0, 2, 1}));
  EXPECT_EQ(h1.normalForm.coefficients[2], (std::vector<uint64_t>{0, 0, 2}));
  // Check exact Howell upper-entry bound: above pivot 2^v, every entry < 2^v.
  EXPECT_LT(h1.normalForm.coefficients[0][1], h1.normalForm.coefficients[1][1]);
  EXPECT_LT(h1.normalForm.coefficients[0][2], h1.normalForm.coefficients[2][2]);
  EXPECT_LT(h1.normalForm.coefficients[1][2], h1.normalForm.coefficients[2][2]);

  // Reversed & combined rows must yield the EXACT identical canonical matrix.
  ModularEquationSystem permuted;
  permuted.width = 4;
  permuted.coefficients = {
      {0, 0, 2},
      {3, 11, 1}, // 3*R0 + R1 (mod 16)
      {0, 6, 5},  // 3*R1 + R2 (mod 16)
  };
  permuted.constants = {4, (3 * 5 + 6) & 15, (3 * 6 + 4) & 15};
  ModularHowellResult h2 = ModularHowellForm::compute(permuted);
  ASSERT_TRUE(h2.consistent);
  EXPECT_EQ(h1.normalForm.coefficients, h2.normalForm.coefficients);
  EXPECT_EQ(h1.normalForm.constants, h2.normalForm.constants);

  // Ragged rows where row 0 is shorter than row 1 must not drop trailing cols.
  ModularEquationSystem ragged;
  ragged.width = 8;
  ragged.coefficients = {{1}, {0, 1, 3}};
  ragged.constants = {2, 5};
  ModularHowellResult hr = ModularHowellForm::compute(ragged);
  ASSERT_TRUE(hr.consistent);
  EXPECT_EQ(hr.numVars, 3u);
  ASSERT_EQ(hr.normalForm.coefficients.size(), 2u);
  EXPECT_EQ(hr.normalForm.coefficients[0].size(), 3u);
  EXPECT_EQ(hr.normalForm.coefficients[1].size(), 3u);

  ModularSmithResult snf = ModularSmithNormalForm::compute(ragged);
  ASSERT_TRUE(snf.consistent);
  EXPECT_EQ(snf.invariantFactors.size(), 2u);
}

TEST(PlasmaBitVectorExhaustiveSoundness,
     DifferentialHowellProjectionJoinAndSNFOverZ16) {
  std::mt19937 rng(0x5A17C0DEu);
  std::uniform_int_distribution<uint64_t> valDist(0, 15);
  std::uniform_int_distribution<std::size_t> rowCountDist(1, 4);

  for (unsigned trial = 0; trial < 200; ++trial) {
    ModularEquationSystem sys;
    sys.width = 4;
    const std::size_t m = rowCountDist(rng);
    sys.coefficients.assign(m, std::vector<uint64_t>(3, 0));
    sys.constants.assign(m, 0);
    for (std::size_t r = 0; r < m; ++r) {
      for (std::size_t c = 0; c < 3; ++c)
        sys.coefficients[r][c] = valDist(rng);
      sys.constants[r] = valDist(rng);
    }

    const auto concrete = bruteForceSolutions3(sys, 4);
    const ModularHowellResult H = ModularHowellForm::compute(sys);
    ASSERT_EQ(H.consistent, !concrete.empty()) << "trial " << trial;
    if (H.consistent) {
      const auto howellSols = bruteForceSolutions3(H.normalForm, 4);
      ASSERT_EQ(howellSols, concrete) << "trial " << trial;

      // Verify Howell invariants on every pivot row.
      std::vector<std::size_t> leadCols;
      for (std::size_t r = 0; r < H.normalForm.coefficients.size(); ++r) {
        const auto &row = H.normalForm.coefficients[r];
        std::size_t lc = 3;
        for (std::size_t c = 0; c < 3; ++c) {
          if (row[c] != 0) {
            lc = c;
            break;
          }
        }
        ASSERT_LT(lc, 3u) << "zero row in Howell form, trial " << trial;
        const uint64_t piv = row[lc];
        ASSERT_EQ(piv & (piv - 1), 0u) << "pivot not power of 2, trial " << trial;
        if (!leadCols.empty())
          ASSERT_GT(lc, leadCols.back());
        for (std::size_t prev = 0; prev < r; ++prev)
          ASSERT_LT(H.normalForm.coefficients[prev][lc], piv)
              << "upper entry not reduced, trial " << trial;
        leadCols.push_back(lc);
      }

      // Verify canonicality under random unimodular row scrambling.
      ModularEquationSystem scrambled = sys;
      std::shuffle(scrambled.coefficients.begin(), scrambled.coefficients.end(),
                   rng);
      // Re-align constants by shuffling indices jointly instead.
      std::vector<std::size_t> perm(m);
      for (std::size_t i = 0; i < m; ++i)
        perm[i] = i;
      std::shuffle(perm.begin(), perm.end(), rng);
      for (std::size_t i = 0; i < m; ++i) {
        scrambled.coefficients[i] = sys.coefficients[perm[i]];
        scrambled.constants[i] = sys.constants[perm[i]];
      }
      if (m >= 2) {
        const uint64_t mult = valDist(rng);
        for (std::size_t c = 0; c < 3; ++c)
          scrambled.coefficients[0][c] =
              (scrambled.coefficients[0][c] +
               mult * scrambled.coefficients[1][c]) &
              15u;
        scrambled.constants[0] =
            (scrambled.constants[0] + mult * scrambled.constants[1]) & 15u;
      }
      const ModularHowellResult Hsc = ModularHowellForm::compute(scrambled);
      ASSERT_TRUE(Hsc.consistent);
      EXPECT_EQ(H.normalForm.coefficients, Hsc.normalForm.coefficients)
          << "canonicality violated on trial " << trial;
      EXPECT_EQ(H.normalForm.constants, Hsc.normalForm.constants)
          << "canonicality violated on trial " << trial;

      // Verify exact prefix projection for k = 1 (eliminating x0).
      const ModularHowellResult proj1 = ModularHowellForm::projectPrefix(sys, 1);
      ASSERT_TRUE(proj1.consistent);
      std::set<std::pair<uint64_t, uint64_t>> expectedProj1;
      for (const auto &v : concrete)
        expectedProj1.insert({v[1], v[2]});
      std::set<std::pair<uint64_t, uint64_t>> actualProj1;
      for (uint64_t x1 = 0; x1 < 16; ++x1) {
        for (uint64_t x2 = 0; x2 < 16; ++x2) {
          bool ok = true;
          for (std::size_t r = 0; r < proj1.normalForm.coefficients.size(); ++r) {
            const uint64_t sum =
                proj1.normalForm.constants[r] +
                proj1.normalForm.coefficients[r][0] * x1 +
                proj1.normalForm.coefficients[r][1] * x2;
            if ((sum & 15u) != 0) {
              ok = false;
              break;
            }
          }
          if (ok)
            actualProj1.insert({x1, x2});
        }
      }
      ASSERT_EQ(actualProj1, expectedProj1) << "projectPrefix(1), trial " << trial;

      // Verify implies() against brute-force truth on 5 random equations.
      for (unsigned q = 0; q < 5; ++q) {
        std::vector<uint64_t> eq = {valDist(rng), valDist(rng), valDist(rng)};
        const uint64_t c = valDist(rng);
        bool concreteImplies = true;
        for (const auto &v : concrete) {
          if (((eq[0] * v[0] + eq[1] * v[1] + eq[2] * v[2] + c) & 15u) != 0) {
            concreteImplies = false;
            break;
          }
        }
        EXPECT_EQ(ModularHowellForm::implies(H, eq, c), concreteImplies)
            << "implies mismatch on trial " << trial;
      }
    }

    // Verify Smith Normal Form U*A*V == D and consistency / invariant ordering.
    const ModularSmithResult snf = ModularSmithNormalForm::compute(sys);
    ASSERT_EQ(snf.consistent, !concrete.empty()) << "SNF consistency trial " << trial;
    for (std::size_t k = 1; k < snf.invariantValuations.size(); ++k)
      ASSERT_LE(snf.invariantValuations[k - 1], snf.invariantValuations[k])
          << "SNF valuations non-monotonic trial " << trial;
    for (std::size_t i = 0; i < m; ++i) {
      for (std::size_t j = 0; j < 3; ++j) {
        uint64_t prod = 0;
        for (std::size_t a = 0; a < m; ++a) {
          for (std::size_t b = 0; b < 3; ++b) {
            prod = (prod + snf.rowTransform[i][a] * sys.coefficients[a][b] *
                               snf.columnTransform[b][j]) &
                   15u;
          }
        }
        const uint64_t expected = (i == j && i < snf.invariantFactors.size())
                                      ? (snf.invariantFactors[i] & 15u)
                                      : 0u;
        ASSERT_EQ(prod, expected) << "U*A*V != D trial " << trial;
      }
    }
  }

  // Verify Howell affine-hull join soundness & minimality on 50 random pairs.
  for (unsigned trial = 0; trial < 50; ++trial) {
    auto makeRandomSys = [&]() {
      ModularEquationSystem s;
      s.width = 4;
      const std::size_t m = 1 + (rng() % 3);
      s.coefficients.assign(m, std::vector<uint64_t>(3, 0));
      s.constants.assign(m, 0);
      for (std::size_t r = 0; r < m; ++r) {
        for (std::size_t c = 0; c < 3; ++c)
          s.coefficients[r][c] = valDist(rng);
        s.constants[r] = valDist(rng);
      }
      return s;
    };
    const ModularEquationSystem s1 = makeRandomSys();
    const ModularEquationSystem s2 = makeRandomSys();
    const ModularHowellResult H1 = ModularHowellForm::compute(s1);
    const ModularHowellResult H2 = ModularHowellForm::compute(s2);
    const ModularHowellResult J12 = ModularHowellForm::join(H1, H2);
    const ModularHowellResult J21 = ModularHowellForm::join(H2, H1);
    ASSERT_EQ(J12.consistent, J21.consistent);
    EXPECT_EQ(J12.normalForm.coefficients, J21.normalForm.coefficients);
    EXPECT_EQ(J12.normalForm.constants, J21.normalForm.constants);
    if (J12.consistent) {
      const auto solsJ = bruteForceSolutions3(J12.normalForm, 4);
      std::set<std::array<uint64_t, 3>> setJ(solsJ.begin(), solsJ.end());
      for (const auto &v : bruteForceSolutions3(s1, 4))
        ASSERT_TRUE(setJ.count(v)) << "join lost H1 solution trial " << trial;
      for (const auto &v : bruteForceSolutions3(s2, 4))
        ASSERT_TRUE(setJ.count(v)) << "join lost H2 solution trial " << trial;
      // Minimality: every row in J12 must hold on both H1 and H2, and any
      // equation holding on both H1 and H2 must be implied by J12.
      for (unsigned q = 0; q < 5; ++q) {
        std::vector<uint64_t> eq = {valDist(rng), valDist(rng), valDist(rng)};
        const uint64_t c = valDist(rng);
        const bool holdsBoth =
            ModularHowellForm::implies(H1, eq, c) &&
            ModularHowellForm::implies(H2, eq, c);
        EXPECT_EQ(ModularHowellForm::implies(J12, eq, c), holdsBoth)
            << "join minimality violated trial " << trial;
      }
    }
  }
}

TEST(PlasmaBitVectorExhaustiveSoundness,
     ExhaustiveFourBitModularMultiplyAndBitVectorIntervalAssume) {
  // 1) Exhaustive soundness of multiplyConstantModular over all 4-bit ranges
  //    (both non-wrapped and wrapped) and all 16 multipliers.
  for (uint64_t lo = 0; lo < 16; ++lo) {
    for (uint64_t hi = 0; hi < 16; ++hi) {
      const llvm::ConstantRange range =
          lo == hi ? llvm::ConstantRange::getFull(4)
                   : llvm::ConstantRange(llvm::APInt(4, lo), llvm::APInt(4, hi));
      for (uint64_t coeff = 0; coeff < 16; ++coeff) {
        const llvm::ConstantRange prod =
            bitvector_detail::multiplyConstantModular(range, coeff, 4);
        for (uint64_t x = 0; x < 16; ++x) {
          if (range.contains(llvm::APInt(4, x))) {
            const uint64_t y = (coeff * x) & 15u;
            ASSERT_TRUE(prod.contains(llvm::APInt(4, y)))
                << "lo=" << lo << " hi=" << hi << " coeff=" << coeff
                << " x=" << x << " y=" << y;
          }
        }
      }
    }
  }

  // 2) Exhaustive soundness of BitVectorIntervalDomain::assumeCondition across
  //    all 10 ICmp predicates on i4 and i1.
  llvm::LLVMContext context;
  llvm::Module module("bvi-icmp", context);
  const llvm::CmpInst::Predicate preds[] = {
      llvm::CmpInst::ICMP_EQ,  llvm::CmpInst::ICMP_NE,
      llvm::CmpInst::ICMP_ULT, llvm::CmpInst::ICMP_ULE,
      llvm::CmpInst::ICMP_UGT, llvm::CmpInst::ICMP_UGE,
      llvm::CmpInst::ICMP_SLT, llvm::CmpInst::ICMP_SLE,
      llvm::CmpInst::ICMP_SGT, llvm::CmpInst::ICMP_SGE};

  BitVectorIntervalDomain bvInterval;
  for (unsigned bw : {1u, 4u}) {
    auto *intTy = llvm::IntegerType::get(context, bw);
    auto *fnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                                         {intTy, intTy}, false);
    auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                      "cmp_" + std::to_string(bw), module);
    auto *bb = llvm::BasicBlock::Create(context, "entry", fn);
    llvm::IRBuilder<> builder(bb);
    auto *a = fn->getArg(0);
    auto *b = fn->getArg(1);
    const uint64_t mod = uint64_t{1} << bw;

    for (auto pred : preds) {
      auto *cmp = builder.CreateICmp(pred, a, b);
      for (uint64_t x = 0; x < mod; ++x) {
        for (uint64_t y = 0; y < mod; ++y) {
          BitVectorIntervalState st = bvInterval.top();
          st.setRange(a, llvm::ConstantRange(llvm::APInt(bw, x)));
          st.setRange(b, llvm::ConstantRange(llvm::APInt(bw, y)));
          const bool truth = evalConcreteICmp(pred, x, y, bw);
          auto stT = bvInterval.assumeCondition(st, cmp, true);
          auto stF = bvInterval.assumeCondition(st, cmp, false);
          if (truth) {
            ASSERT_FALSE(bvInterval.isBottom(stT));
            EXPECT_TRUE(stT.getRange(a).contains(llvm::APInt(bw, x)));
            EXPECT_TRUE(stT.getRange(b).contains(llvm::APInt(bw, y)));
          } else {
            ASSERT_FALSE(bvInterval.isBottom(stF));
            EXPECT_TRUE(stF.getRange(a).contains(llvm::APInt(bw, x)));
            EXPECT_TRUE(stF.getRange(b).contains(llvm::APInt(bw, y)));
          }
        }
      }
    }
    builder.CreateRetVoid();
  }
}

TEST(PlasmaBitVectorExhaustiveSoundness,
     AtomicRMWInvalidatesBitVectorMemoryAndZ3AlphaHatIsSound) {
  llvm::LLVMContext context;
  llvm::Module module("atomic-and-z3", context);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i32Ptr = i32->getPointerTo();
  auto *fnTy = llvm::FunctionType::get(i32, {i32Ptr}, false);
  auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                    "atomic_fn", module);
  auto *bb = llvm::BasicBlock::Create(context, "entry", fn);
  llvm::IRBuilder<> builder(bb);
  auto *p = fn->getArg(0);
  builder.CreateStore(llvm::ConstantInt::get(i32, 42), p);
  builder.CreateAtomicRMW(llvm::AtomicRMWInst::Add, p,
                          llvm::ConstantInt::get(i32, 1), llvm::MaybeAlign(4),
                          llvm::AtomicOrdering::SequentiallyConsistent);
  auto *ld = builder.CreateLoad(i32, p);
  builder.CreateRet(ld);

  BitVectorMemoryDomain mem;
  auto st = mem.post(Transition::makeEdge(0, bb, nullptr), mem.top());
  ASSERT_FALSE(mem.isBottom(st));
  // The store of 42 must be invalidated by AtomicRMW before the load.
  EXPECT_TRUE(st.stores().empty());
  EXPECT_EQ(st.constraints().size(), 1u);

  // Differential Z3 alphaHatBVI soundness on a 4-bit nonlinear formula:
  //   (x & 3) == 2 && y == x + 1 && x <=u 11.
  auto *i4 = llvm::IntegerType::get(context, 4);
  auto *zFnTy =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i4, i4}, false);
  auto *zFn = llvm::Function::Create(zFnTy, llvm::GlobalValue::ExternalLinkage,
                                     "z3_fn", module);
  auto *x = zFn->getArg(0);
  auto *y = zFn->getArg(1);

  z3::context zctx;
  BitVectorSymbolicContext sctx(zctx, 32);
  z3::expr zx = zctx.bv_const("x", 4);
  z3::expr zy = zctx.bv_const("y", 4);
  sctx.bind(x, zx);
  sctx.bind(y, zy);
  z3::expr phi = ((zx & zctx.bv_val(3, 4)) == zctx.bv_val(2, 4)) &&
                 (zy == zx + zctx.bv_val(1, 4)) &&
                 z3::ule(zx, zctx.bv_val(11, 4));

  auto abs =
      BitVectorSymbolicAbstraction::alphaHatBVI(sctx, phi, {x, y}, 4, {x, y});
  ASSERT_FALSE(abs.first.isBottom());
  ASSERT_FALSE(abs.second.isBottom());
  // Exact concrete models: x in {2, 6, 10}, y = x + 1 in {3, 7, 11}.
  for (uint64_t xv : {2u, 6u, 10u}) {
    const uint64_t yv = (xv + 1) & 15u;
    EXPECT_TRUE(abs.second.getRange(x).contains(llvm::APInt(4, xv)));
    EXPECT_TRUE(abs.second.getRange(y).contains(llvm::APInt(4, yv)));
  }
  EXPECT_EQ(BitVectorIntervalDomain::queryInterval(abs.second, x),
            (Interval{2, 10, false}));
  EXPECT_EQ(BitVectorIntervalDomain::queryInterval(abs.second, y),
            (Interval{3, 11, false}));
}

TEST(PlasmaBitVectorExhaustiveSoundness,
     ExhaustiveI1SExtZExtAndSignedCmpAcrossAllBVSBaseDomains) {
  llvm::LLVMContext context;
  llvm::Module module("i1-soundness", context);
  auto *i1 = llvm::Type::getInt1Ty(context);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *fnTy =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i1, i1}, false);
  auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                    "i1_ops", module);
  auto *entry = llvm::BasicBlock::Create(context, "entry", fn);
  auto *tBB = llvm::BasicBlock::Create(context, "t", fn);
  auto *fBB = llvm::BasicBlock::Create(context, "f", fn);
  llvm::IRBuilder<> builder(entry);
  auto *a = fn->getArg(0);
  auto *b = fn->getArg(1);
  auto *sextA = builder.CreateSExt(a, i8, "sext_a");
  auto *zextA = builder.CreateZExt(a, i8, "zext_a");
  auto *cmpSlt = builder.CreateICmpSLT(a, b, "cmp_slt");
  builder.CreateCondBr(cmpSlt, tBB, fBB);
  builder.SetInsertPoint(tBB);
  builder.CreateRetVoid();
  builder.SetInsertPoint(fBB);
  builder.CreateRetVoid();

  const Transition tTrue = Transition::makeEdge(0, entry, tBB);
  const Transition tFalse = Transition::makeEdge(1, entry, fBB);

  auto verifyDomain = [&](auto &dom) {
    using Dom = std::decay_t<decltype(dom)>;
    auto refineSt = [&](typename Dom::State &st, const llvm::Value *v,
                        const Interval &iv) {
      if constexpr (std::is_same_v<typename Dom::State, OctagonState>) {
        OctagonDomain::refineInterval(st, v, iv);
      } else {
        for (auto &d : st.disjuncts)
          bitvector_detail::refineInterval(dom.baseDomain(), d, v, iv);
      }
    };
    for (int64_t av : {int64_t{0}, int64_t{1}}) {
      for (int64_t bv : {int64_t{0}, int64_t{1}}) {
        auto st = dom.top();
        refineSt(st, a, Interval::point(av));
        refineSt(st, b, Interval::point(bv));
        const int64_t expectedSext = av ? -1 : 0;
        const int64_t expectedZext = av ? 1 : 0;
        // Signed 1-bit comparison: 1 is -1, 0 is 0 => (1 <_s 0) is TRUE!
        const bool expectedSlt = (av == 1 && bv == 0);

        auto postT = dom.post(tTrue, st);
        auto postF = dom.post(tFalse, st);
        if (expectedSlt) {
          ASSERT_FALSE(dom.isBottom(postT));
          EXPECT_TRUE(intervalContains(Dom::queryInterval(postT, sextA),
                                       expectedSext));
          EXPECT_TRUE(intervalContains(Dom::queryInterval(postT, zextA),
                                       expectedZext));
        } else {
          ASSERT_FALSE(dom.isBottom(postF));
          EXPECT_TRUE(intervalContains(Dom::queryInterval(postF, sextA),
                                       expectedSext));
          EXPECT_TRUE(intervalContains(Dom::queryInterval(postF, zextA),
                                       expectedZext));
        }
      }
    }
    // Check non-singleton i1 input a in [0, 1], b = 0:
    // true branch of `a <_s 0` must prove a == 1 and sext(a) == -1!
    auto stSym = dom.top();
    refineSt(stSym, a, Interval{0, 1, false});
    refineSt(stSym, b, Interval::point(0));
    auto postT = dom.post(tTrue, stSym);
    ASSERT_FALSE(dom.isBottom(postT));
    EXPECT_TRUE(intervalContains(Dom::queryInterval(postT, a), 1));
    EXPECT_TRUE(intervalContains(Dom::queryInterval(postT, sextA), -1));
  };

  BVS<OctagonDomain> bvsOct;
  BVSFD<OctagonDomain, 2> fdOct;
  BVSFD<ZoneDomain, 2> fdZone;
  BVSFD<PackedOctagonDomain, 2> fdPOct;
  BVSFD<PackedZoneDomain, 2> fdPZone;
  BVSFD<IntervalDomain, 2> fdIv;
  verifyDomain(bvsOct);
  verifyDomain(fdOct);
  verifyDomain(fdZone);
  verifyDomain(fdPOct);
  verifyDomain(fdPZone);
  verifyDomain(fdIv);
}

TEST(PlasmaBitVectorExhaustiveSoundness,
     ExhaustiveFourBitLazyArithmeticAndBranchesAnd64BitConstants) {
  llvm::LLVMContext context;
  llvm::Module module("i4-lazy-soundness", context);
  auto *i4 = llvm::IntegerType::get(context, 4);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);

  // 1) Exhaustive 4-bit lazy arithmetic chain:
  //    sum = add i4 x, 5
  //    diff = sub i4 sum, y
  //    mul3 = mul i4 diff, 3
  //    sh1 = shl i4 x, 1
  //    sdiv2 = sdiv i4 sum, 2
  //    udiv2 = udiv i4 sum, 2
  //    ashr1 = ashr i4 sum, 1
  //    lshr1 = lshr i4 sum, 1
  //    sext8 = sext i4 sum to i8
  //    zext8 = zext i4 sum to i8
  //    tr4 = trunc i8 sext8 to i4
  auto *fnTy =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i4, i4}, false);
  auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                    "i4_ops", module);
  auto *entry = llvm::BasicBlock::Create(context, "entry", fn);
  auto *tBB = llvm::BasicBlock::Create(context, "t", fn);
  auto *fBB = llvm::BasicBlock::Create(context, "f", fn);
  llvm::IRBuilder<> builder(entry);
  auto *x = fn->getArg(0);
  auto *y = fn->getArg(1);
  auto *sum = builder.CreateAdd(x, llvm::ConstantInt::get(i4, 5), "sum");
  auto *diff = builder.CreateSub(sum, y, "diff");
  auto *mul3 = builder.CreateMul(diff, llvm::ConstantInt::get(i4, 3), "mul3");
  auto *sh1 = builder.CreateShl(x, llvm::ConstantInt::get(i4, 1), "sh1");
  auto *sdiv2 =
      builder.CreateSDiv(sum, llvm::ConstantInt::get(i4, 2), "sdiv2");
  auto *udiv2 =
      builder.CreateUDiv(sum, llvm::ConstantInt::get(i4, 2), "udiv2");
  auto *ashr1 =
      builder.CreateAShr(sum, llvm::ConstantInt::get(i4, 1), "ashr1");
  auto *lshr1 =
      builder.CreateLShr(sum, llvm::ConstantInt::get(i4, 1), "lshr1");
  auto *sext8 = builder.CreateSExt(sum, i8, "sext8");
  auto *zext8 = builder.CreateZExt(sum, i8, "zext8");
  auto *tr4 = builder.CreateTrunc(sext8, i4, "tr4");
  auto *cmp = builder.CreateICmpULT(sum, y, "cmp_ult");
  builder.CreateCondBr(cmp, tBB, fBB);
  builder.SetInsertPoint(tBB);
  builder.CreateRetVoid();
  builder.SetInsertPoint(fBB);
  builder.CreateRetVoid();

  const Transition tTrue = Transition::makeEdge(0, entry, tBB);
  const Transition tFalse = Transition::makeEdge(1, entry, fBB);

  auto verify4Bit = [&](auto &dom) {
    using Dom = std::decay_t<decltype(dom)>;
    for (uint64_t xv = 0; xv < 16; ++xv) {
      for (uint64_t yv = 0; yv < 16; ++yv) {
        const int64_t sx = signExtendSmall(xv, 4);
        const int64_t sy = signExtendSmall(yv, 4);
        const uint64_t sumU = (xv + 5) & 15u;
        const int64_t sumS = signExtendSmall(sumU, 4);
        const uint64_t diffU = (sumU - yv) & 15u;
        const int64_t diffS = signExtendSmall(diffU, 4);
        const int64_t mul3S = signExtendSmall((diffU * 3) & 15u, 4);
        const int64_t sh1S = signExtendSmall((xv << 1) & 15u, 4);
        const int64_t sdiv2S = sumS / 2;
        const int64_t udiv2S = signExtendSmall(sumU / 2, 4);
        const int64_t ashr1S = (sumS >= 0) ? (sumS / 2) : ((sumS - 1) / 2);
        const int64_t lshr1S = signExtendSmall(sumU >> 1, 4);
        const int64_t sext8S = sumS;
        const int64_t zext8S = static_cast<int64_t>(sumU);
        const int64_t tr4S = sumS;
        const bool taken = sumU < yv;

        auto st = dom.top();
        for (auto &d : st.disjuncts) {
          bitvector_detail::refineInterval(dom.baseDomain(), d, x,
                                           Interval::point(sx));
          bitvector_detail::refineInterval(dom.baseDomain(), d, y,
                                           Interval::point(sy));
        }
        auto post = dom.post(taken ? tTrue : tFalse, st);
        ASSERT_FALSE(dom.isBottom(post))
            << "xv=" << xv << " yv=" << yv << " taken=" << taken;
        EXPECT_TRUE(intervalContains(Dom::queryInterval(post, sum), sumS));
        EXPECT_TRUE(intervalContains(Dom::queryInterval(post, diff), diffS));
        EXPECT_TRUE(intervalContains(Dom::queryInterval(post, mul3), mul3S));
        EXPECT_TRUE(intervalContains(Dom::queryInterval(post, sh1), sh1S));
        EXPECT_TRUE(intervalContains(Dom::queryInterval(post, sdiv2), sdiv2S));
        EXPECT_TRUE(intervalContains(Dom::queryInterval(post, udiv2), udiv2S));
        EXPECT_TRUE(intervalContains(Dom::queryInterval(post, ashr1), ashr1S));
        EXPECT_TRUE(intervalContains(Dom::queryInterval(post, lshr1), lshr1S));
        EXPECT_TRUE(intervalContains(Dom::queryInterval(post, sext8), sext8S));
        EXPECT_TRUE(intervalContains(Dom::queryInterval(post, zext8), zext8S));
        EXPECT_TRUE(intervalContains(Dom::queryInterval(post, tr4), tr4S));
      }
    }
  };

  BVSFD<OctagonDomain, 2> fdOct;
  BVSFD<ZoneDomain, 2> fdZone;
  BVSFD<PackedOctagonDomain, 2> fdPOct;
  BVSFD<PackedZoneDomain, 2> fdPZone;
  verify4Bit(fdOct);
  verify4Bit(fdZone);
  verify4Bit(fdPOct);
  verify4Bit(fdPZone);

  // 2) Constant-edge regressions: sub i64 %a, INT64_MIN; mul i8 3, 5;
  //    shl i8 3, 2; unsigned i64 comparison on [-10, 5].
  auto *cFnTy =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false);
  auto *cFn = llvm::Function::Create(cFnTy, llvm::GlobalValue::ExternalLinkage,
                                     "const_edges", module);
  auto *cEntry = llvm::BasicBlock::Create(context, "entry", cFn);
  auto *cT = llvm::BasicBlock::Create(context, "t", cFn);
  auto *cF = llvm::BasicBlock::Create(context, "f", cFn);
  llvm::IRBuilder<> cb(cEntry);
  auto *a64 = cFn->getArg(0);
  auto *subMin = cb.CreateSub(
      a64, llvm::ConstantInt::get(i64, std::numeric_limits<int64_t>::min()),
      "sub_min");
  auto *mulCC =
      cb.CreateMul(llvm::ConstantInt::get(i8, 3), llvm::ConstantInt::get(i8, 5),
                   "mul_cc");
  auto *shlCC =
      cb.CreateShl(llvm::ConstantInt::get(i8, 3), llvm::ConstantInt::get(i8, 2),
                   "shl_cc");
  auto *ult100 =
      cb.CreateICmpULT(a64, llvm::ConstantInt::get(i64, 100), "ult100");
  cb.CreateCondBr(ult100, cT, cF);
  cb.SetInsertPoint(cT);
  cb.CreateRetVoid();
  cb.SetInsertPoint(cF);
  cb.CreateRetVoid();

  using FD2 = BVSFD<OctagonDomain, 2>;
  auto st64 = fdOct.top();
  for (auto &d : st64.disjuncts)
    OctagonDomain::refineInterval(d, a64, Interval{-10, 5, false});

  auto postCT = fdOct.post(Transition::makeEdge(10, cEntry, cT), st64);
  auto postCF = fdOct.post(Transition::makeEdge(11, cEntry, cF), st64);
  ASSERT_FALSE(fdOct.isBottom(postCT));
  ASSERT_FALSE(fdOct.isBottom(postCF));
  EXPECT_EQ(FD2::queryInterval(postCT, mulCC), Interval::point(15));
  EXPECT_EQ(FD2::queryInterval(postCT, shlCC), Interval::point(12));
  // Sound containment: a64 = 0 satisfies ult 100 and 0 - INT64_MIN == INT64_MIN;
  // a64 = -10 fails ult 100 (2^64 - 10 >= 100).
  EXPECT_TRUE(intervalContains(FD2::queryInterval(postCT, a64), 0));
  EXPECT_TRUE(intervalContains(FD2::queryInterval(postCT, a64), 5));
  EXPECT_TRUE(intervalContains(FD2::queryInterval(postCT, subMin),
                               std::numeric_limits<int64_t>::min()));
  EXPECT_TRUE(intervalContains(FD2::queryInterval(postCF, a64), -10));
  EXPECT_TRUE(intervalContains(FD2::queryInterval(postCF, a64), -1));
}

TEST(PlasmaBitVectorExhaustiveSoundness,
     ReinterpreterK1DeferredCollapseSExtI1ShlSwappedCmpAndPhiSwap) {
  llvm::LLVMContext context;
  llvm::Module module("reinterp-soundness", context);
  auto *i1 = llvm::Type::getInt1Ty(context);
  auto *i8 = llvm::Type::getInt8Ty(context);

  // 1) K = 1 BitVectorReinterpreter deferred quadrant collapse:
  //    x in [0, 128] wrapped to signed i8 yields [0, 127] ⊔ [-128, -128];
  //    branching on `x >= 0` must discard [-128, -128] BEFORE merging to K = 1.
  auto *k1FnTy =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i8}, false);
  auto *k1Fn = llvm::Function::Create(
      k1FnTy, llvm::GlobalValue::ExternalLinkage, "k1_fn", module);
  auto *x = k1Fn->getArg(0);

  BitVectorReinterpreter<OctagonDomain, 1> interpK1;
  const llvm::Value *xPost =
      interpK1.registerVariable(x, BitVectorWrapType::signedType(8));
  auto a = interpK1.identity();
  for (auto &d : a.disjuncts)
    OctagonDomain::refineInterval(d, x, Interval{0, 127, false});
  // Add 1 lazily: x' = x + 1 in [1, 128].
  a = interpK1.evalStmt(
      elang::Stmt::makeAssign(
          x, elang::Expr::makeAdd(elang::Expr::makeVar(x),
                                  elang::Expr::makeConst(1))),
      a);
  // Branch on `x >=_s8 0`: overflow case x = 127 (x' = -128) must be discarded.
  auto br = elang::Next::makeCondBranch(
      x, elang::CompareOp::Ge, BitVectorWrapType::signedType(8),
      elang::Expr::makeConst(0), "nonneg", elang::Next::makeJump("neg"));
  auto taken = interpK1.evalNext(br, a, "nonneg");
  ASSERT_FALSE(interpK1.disjunctiveDomain().isBottom(taken));
  using FD1 = FiniteDisjunctiveDomain<OctagonDomain>;
  EXPECT_EQ(FD1::queryInterval(taken, xPost), (Interval{1, 127, false}));
  EXPECT_EQ(FD1::queryInterval(taken, x), (Interval{0, 126, false}));

  // 2) reinterpretLLVMTransition: sext i1, shl, swapped const-LHS icmp, and
  //    simultaneous PHINode swap (`phiX <- y`, `phiY <- x`).
  auto *fnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                                       {i1, i8, i8}, false);
  auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                    "llvm_reinterp", module);
  auto *entry = llvm::BasicBlock::Create(context, "entry", fn);
  auto *loop = llvm::BasicBlock::Create(context, "loop", fn);
  auto *exitBB = llvm::BasicBlock::Create(context, "exit", fn);

  llvm::IRBuilder<> b(entry);
  auto *flag = fn->getArg(0);
  auto *p = fn->getArg(1);
  auto *q = fn->getArg(2);
  auto *sextFlag = b.CreateSExt(flag, i8, "sext_flag");
  auto *shlConst =
      b.CreateShl(llvm::ConstantInt::get(i8, 6), llvm::ConstantInt::get(i8, 1),
                  "shl_const");
  auto *shlZero = b.CreateShl(p, llvm::ConstantInt::get(i8, 0), "shl_zero");
  // Swapped constant-LHS comparison: 5 <_s p  <=>  p >= 6.
  auto *cmpSwap =
      b.CreateICmpSLT(llvm::ConstantInt::get(i8, 5), p, "cmp_swap");
  b.CreateCondBr(cmpSwap, loop, exitBB);

  b.SetInsertPoint(loop);
  auto *phiX = b.CreatePHI(i8, 2, "phi_x");
  auto *phiY = b.CreatePHI(i8, 2, "phi_y");
  phiX->addIncoming(p, entry);
  phiY->addIncoming(q, entry);
  phiX->addIncoming(phiY, loop);
  phiY->addIncoming(phiX, loop);
  auto *cmpFlag =
      b.CreateICmpSLT(flag, llvm::ConstantInt::getFalse(context), "flag_slt_0");
  b.CreateCondBr(cmpFlag, loop, exitBB);

  b.SetInsertPoint(exitBB);
  b.CreateRetVoid();

  BitVectorReinterpreter<OctagonDomain, 2> interp;
  const llvm::Value *flagPost =
      interp.registerVariable(flag, BitVectorWrapType::unsignedType(1));
  const llvm::Value *pPost =
      interp.registerVariable(p, BitVectorWrapType::signedType(8));
  const llvm::Value *qPost =
      interp.registerVariable(q, BitVectorWrapType::signedType(8));
  const llvm::Value *sextPost =
      interp.registerVariable(sextFlag, BitVectorWrapType::signedType(8));
  const llvm::Value *shlConstPost =
      interp.registerVariable(shlConst, BitVectorWrapType::signedType(8));
  const llvm::Value *shlZeroPost =
      interp.registerVariable(shlZero, BitVectorWrapType::signedType(8));
  const llvm::Value *phiXPost =
      interp.registerVariable(phiX, BitVectorWrapType::signedType(8));
  const llvm::Value *phiYPost =
      interp.registerVariable(phiY, BitVectorWrapType::signedType(8));
  (void)pPost;
  (void)qPost;

  auto tEntryLoop =
      interp.reinterpretLLVMTransition(Transition::makeEdge(0, entry, loop));
  ASSERT_FALSE(interp.disjunctiveDomain().isBottom(tEntryLoop));
  using FD2 = FiniteDisjunctiveDomain<OctagonDomain>;
  // Swapped comparison 5 <_s p enforces p >= 6.
  EXPECT_EQ(FD2::queryInterval(tEntryLoop, p), (Interval{6, 127, false}));
  EXPECT_EQ(FD2::queryInterval(tEntryLoop, phiXPost), (Interval{6, 127, false}));
  // sext i1 lies in [-1, 0], shl 6 << 1 == 12, and shl p << 0 == p in [6, 127].
  EXPECT_EQ(FD2::queryInterval(tEntryLoop, sextPost), (Interval{-1, 0, false}));
  EXPECT_EQ(FD2::queryInterval(tEntryLoop, shlConstPost), Interval::point(12));
  EXPECT_EQ(FD2::queryInterval(tEntryLoop, shlZeroPost),
            (Interval{6, 127, false}));
  // And multiplying a bounded variable by 2 via evalStmt yields exact [12, 254].
  auto scaled = interp.evalStmt(
      elang::Stmt::makeAssign(
          q, elang::Expr::makeMul(elang::Expr::makeVar(p),
                                  elang::Expr::makeConst(2))),
      tEntryLoop);
  EXPECT_EQ(FD2::queryInterval(scaled, qPost), (Interval{12, 254, false}));

  // Self-loop edge `loop -> loop`: `flag <_s false` forces `flag == 1`, and
  // simultaneous PHIs swap `phiX' = phiY` and `phiY' = phiX`.
  auto tSwap =
      interp.reinterpretLLVMTransition(Transition::makeEdge(1, loop, loop));
  ASSERT_FALSE(interp.disjunctiveDomain().isBottom(tSwap));
  EXPECT_EQ(FD2::queryInterval(tSwap, flagPost), Interval::point(1));
  // Test concrete pre-state phiX = 10, phiY = 20 => post phiX' = 20, phiY' = 10.
  for (auto &d : tSwap.disjuncts) {
    OctagonDomain::refineInterval(d, phiX, Interval::point(10));
    OctagonDomain::refineInterval(d, phiY, Interval::point(20));
  }
  EXPECT_EQ(FD2::queryInterval(tSwap, phiXPost), Interval::point(20));
  EXPECT_EQ(FD2::queryInterval(tSwap, phiYPost), Interval::point(10));
}

TEST(PlasmaBitVectorExhaustiveSoundness,
     Pass5Regressions64BitAlphaHatTruncI128VolatileMemoryAndInterprocBVI) {
  llvm::LLVMContext context;
  llvm::Module module("pass5-regressions", context);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *i128 = llvm::Type::getInt128Ty(context);

  // 1) 64-bit alphaHatI overflow regression (witness == 0, maxHi == UINT64_MAX)
  //    + Z3 symbol-name collision across two distinct Values both named "v".
  auto *f1Ty =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false);
  auto *f1 = llvm::Function::Create(f1Ty, llvm::GlobalValue::ExternalLinkage,
                                    "f1", module);
  auto *f2 = llvm::Function::Create(f1Ty, llvm::GlobalValue::ExternalLinkage,
                                    "f2", module);
  auto *v1 = f1->getArg(0);
  auto *v2 = f2->getArg(0);
  v1->setName("v");
  v2->setName("v");

  {
    z3::context zctx;
    BitVectorSymbolicContext sctx(zctx, 64);
    z3::expr zv1 = sctx.exprFor(v1, 64);
    z3::expr zv2 = sctx.exprFor(v2, 64);
    // Distinct llvm::Values with identical names must map to distinct Z3 vars.
    z3::expr phi = (zv1 == zctx.bv_val(uint64_t{0}, 64) ||
                    zv1 == zctx.bv_val(uint64_t{100}, 64)) &&
                   (zv2 == zctx.bv_val(uint64_t{0}, 64) ||
                    zv2 == zctx.bv_val(~uint64_t{0}, 64));
    BitVectorIntervalState iv =
        BitVectorSymbolicAbstraction::alphaHatI(sctx, phi, {v1, v2});
    ASSERT_FALSE(iv.isBottom());
    EXPECT_EQ(BitVectorIntervalDomain::queryInterval(iv, v1),
              (Interval{0, 100, false}));
    EXPECT_TRUE(iv.getRange(v2).isFullSet());
  }

  // 2) trunc i128 %wide to i64 must not crash BitVectorIntervalDomain::post.
  {
    auto *wFnTy = llvm::FunctionType::get(i64, {i128}, false);
    auto *wFn = llvm::Function::Create(
        wFnTy, llvm::GlobalValue::ExternalLinkage, "trunc_i128", module);
    auto *bb = llvm::BasicBlock::Create(context, "entry", wFn);
    llvm::IRBuilder<> b(bb);
    auto *tr = b.CreateTrunc(wFn->getArg(0), i64, "tr64");
    b.CreateRet(tr);

    BitVectorIntervalDomain ivDom;
    auto st = ivDom.post(Transition::makeEdge(0, bb, nullptr), ivDom.top());
    ASSERT_FALSE(ivDom.isBottom(st));
    EXPECT_TRUE(st.getRange(tr).isFullSet());
  }

  // 3) Volatile loads from the same pointer must NOT be equated in BVME.
  {
    auto *vFnTy = llvm::FunctionType::get(i32, {i32->getPointerTo()}, false);
    auto *vFn = llvm::Function::Create(
        vFnTy, llvm::GlobalValue::ExternalLinkage, "vol_load", module);
    auto *bb = llvm::BasicBlock::Create(context, "entry", vFn);
    llvm::IRBuilder<> b(bb);
    auto *ptr = vFn->getArg(0);
    auto *l1 = b.CreateLoad(i32, ptr, /*isVolatile=*/true, "l1");
    auto *l2 = b.CreateLoad(i32, ptr, /*isVolatile=*/true, "l2");
    b.CreateRet(b.CreateSub(l1, l2));

    BitVectorMemoryEqualityDomain bvme;
    auto st = bvme.post(Transition::makeEdge(0, bb, nullptr), bvme.top());
    ASSERT_FALSE(bvme.isBottom(st));
    EXPECT_TRUE(st.first.constraints().empty());
    EXPECT_FALSE(bvme.rightDomain().impliesEqual(
        st.second, bitvector_detail::valueExpression(l1),
        bitvector_detail::valueExpression(l2), 32));
  }

  // 4) expandVar forgets stale constraints on newVar when var is top.
  {
    BitVectorIntervalDomain ivDom;
    auto st = ivDom.top();
    st.setRange(v2, llvm::ConstantRange(llvm::APInt(64, 7)));
    st = ivDom.expandVar(std::move(st), v1, v2);
    EXPECT_TRUE(st.getRange(v2).isFullSet());
  }

  // 5) Interprocedural BVI (postCall -> callee post -> postReturn) preserves
  //    relational equality `res = x + 3 (mod 256)` and exact range `[4, 8]`,
  //    and handles recursive calls without aliasing caller's formal argument.
  {
    auto *calleeTy = llvm::FunctionType::get(i8, {i8}, false);
    auto *callee = llvm::Function::Create(
        calleeTy, llvm::GlobalValue::ExternalLinkage, "add3_i8", module);
    auto *cBB = llvm::BasicBlock::Create(context, "entry", callee);
    llvm::IRBuilder<> cb(cBB);
    auto *cArg = callee->getArg(0);
    auto *cSum = cb.CreateAdd(cArg, llvm::ConstantInt::get(i8, 3), "sum");
    cb.CreateRet(cSum);

    auto *caller = llvm::Function::Create(
        calleeTy, llvm::GlobalValue::ExternalLinkage, "caller_i8", module);
    auto *mBB = llvm::BasicBlock::Create(context, "entry", caller);
    llvm::IRBuilder<> mb(mBB);
    auto *mArg = caller->getArg(0);
    auto *call = mb.CreateCall(callee, {mArg}, "res");
    mb.CreateRet(call);

    BitVectorInequalityDomain bvi;
    auto callerSt = bvi.top();
    callerSt.second.set(mArg, Interval{1, 5, false});

    Transition callTr =
        Transition::makeEnterCall(0, mBB, cBB, 0, 0, callee, call);
    Transition retTr =
        Transition::makeReturnSummary(1, mBB, mBB, 0, 0, callee, call);

    auto calleeEntry = bvi.postCall(callTr, callerSt);
    ASSERT_FALSE(bvi.isBottom(calleeEntry));
    EXPECT_EQ(BitVectorIntervalDomain::queryInterval(calleeEntry.second, cArg),
              (Interval{1, 5, false}));

    auto calleeExit =
        bvi.post(Transition::makeEdge(2, cBB, nullptr, 0, 0), calleeEntry);
    ASSERT_FALSE(bvi.isBottom(calleeExit));

    auto afterRet = bvi.postReturn(retTr, callerSt, calleeExit);
    ASSERT_FALSE(bvi.isBottom(afterRet));
    EXPECT_EQ(BitVectorIntervalDomain::queryInterval(afterRet.second, call),
              (Interval{4, 8, false}));
    // Relational equality `call - mArg - 3 = 0 (mod 256)` preserved across call!
    LinearExpression expectedEq = bitvector_detail::valueExpression(call);
    expectedEq.add(bitvector_detail::valueExpression(mArg), -1);
    expectedEq.constant = expectedEq.constant - 3;
    EXPECT_TRUE(BitVectorEqualityDomain::implies(afterRet.first, expectedEq, 8));

    // Recursive call safety: caller has cArg == 5 and passes cArg - 1 == 4 to
    // itself; calleeEntry must see cArg == 4 (NOT bottom, NOT 5!).
    auto *recBB = llvm::BasicBlock::Create(context, "rec", callee);
    llvm::IRBuilder<> rb(recBB);
    auto *dec = rb.CreateSub(cArg, llvm::ConstantInt::get(i8, 1), "dec");
    auto *recCall = rb.CreateCall(callee, {dec}, "rec_res");
    rb.CreateRet(recCall);

    auto recCaller = bvi.top();
    recCaller.second.set(cArg, Interval::point(5));
    recCaller = bvi.post(
        Transition::makeEdge(3, recBB, nullptr, 0, 1, nullptr, recCall),
        recCaller);
    auto recCalleeEntry = bvi.postCall(
        Transition::makeEnterCall(4, recBB, cBB, 0, 0, callee, recCall),
        recCaller);
    ASSERT_FALSE(bvi.isBottom(recCalleeEntry));
    EXPECT_EQ(
        BitVectorIntervalDomain::queryInterval(recCalleeEntry.second, cArg),
        Interval::point(4));
  }

  // 6) Unreachable SwitchInst on constant returns bottom in I and E.
  {
    auto *swTy =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
    auto *swFn = llvm::Function::Create(
        swTy, llvm::GlobalValue::ExternalLinkage, "sw_const", module);
    auto *entry = llvm::BasicBlock::Create(context, "entry", swFn);
    auto *case7 = llvm::BasicBlock::Create(context, "c7", swFn);
    auto *defBB = llvm::BasicBlock::Create(context, "def", swFn);
    llvm::IRBuilder<> sb(entry);
    auto *sw = sb.CreateSwitch(llvm::ConstantInt::get(i32, 5), defBB, 1);
    sw->addCase(llvm::ConstantInt::get(i32, 7), case7);
    sb.SetInsertPoint(case7);
    sb.CreateRetVoid();
    sb.SetInsertPoint(defBB);
    sb.CreateRetVoid();

    BitVectorIntervalDomain ivDom;
    EXPECT_TRUE(ivDom.isBottom(
        ivDom.post(Transition::makeEdge(0, entry, case7), ivDom.top())));
    BitVectorEqualityDomain eqDom;
    EXPECT_TRUE(eqDom.isBottom(
        eqDom.post(Transition::makeEdge(0, entry, case7), eqDom.top())));
  }
}

TEST(PlasmaBitVectorExhaustiveSoundness,
     Pass8RegressionsNswStrictWrappingK1BranchDeferralAndCompoundCondSwitchPhi) {
  llvm::LLVMContext context;
  llvm::Module module("pass8-regressions", context);
  auto *i8 = llvm::Type::getInt8Ty(context);

  // 1) `mul nsw` and `add nsw` strict two's-complement wrapping across all
  //    BVS/BVSFD base domains (including IntervalDomain via addConstraints).
  {
    auto *fnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                                         {i8, i8}, false);
    auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                      "nsw_wrap", module);
    auto *bb = llvm::BasicBlock::Create(context, "entry", fn);
    llvm::IRBuilder<> b(bb);
    auto *x = fn->getArg(0);
    auto *y = fn->getArg(1);
    auto *mulNsw = b.CreateNSWMul(x, y, "mul_nsw");
    auto *addNsw =
        b.CreateNSWAdd(x, llvm::ConstantInt::get(i8, 1), "add_nsw");
    b.CreateRetVoid();

    const Transition tr = Transition::makeEdge(0, bb, nullptr);
    auto checkDom = [&](auto &dom) {
      using Dom = std::decay_t<decltype(dom)>;
      auto st = dom.top();
      if constexpr (std::is_same_v<typename Dom::State, OctagonState>) {
        OctagonDomain::refineInterval(st, x, Interval{7, 16, false});
        OctagonDomain::refineInterval(st, y, Interval::point(16));
      } else {
        for (auto &d : st.disjuncts) {
          bitvector_detail::refineInterval(dom.baseDomain(), d, x,
                                           Interval{7, 16, false});
          bitvector_detail::refineInterval(dom.baseDomain(), d, y,
                                           Interval::point(16));
        }
      }
      auto post = dom.post(tr, st);
      ASSERT_FALSE(dom.isBottom(post));
      // 7*16 = 112, 8*16 = -128 (wrapped), 16*16 = 0 (wrapped) must ALL be in!
      const Interval mIv = Dom::queryInterval(post, mulNsw);
      EXPECT_TRUE(intervalContains(mIv, 112));
      EXPECT_TRUE(intervalContains(mIv, -128));
      EXPECT_TRUE(intervalContains(mIv, 0));
      EXPECT_TRUE(intervalContains(Dom::queryInterval(post, addNsw), 8));
      EXPECT_TRUE(intervalContains(Dom::queryInterval(post, addNsw), 17));
    };

    BVS<OctagonDomain> bvsOct;
    BVSFD<OctagonDomain, 2> fdOct;
    BVSFD<ZoneDomain, 2> fdZone;
    BVSFD<PackedOctagonDomain, 2> fdPOct;
    BVSFD<IntervalDomain, 2> fdIv;
    checkDom(bvsOct);
    checkDom(fdOct);
    checkDom(fdZone);
    checkDom(fdPOct);
    checkDom(fdIv);

    // BVSFD<IntervalDomain, 2> splits wrap quadrants for `add nsw [126, 127], 1`.
    auto stIv = fdIv.top();
    for (auto &d : stIv.disjuncts)
      IntervalDomain::refineInterval(d, x, Interval{126, 127, false});
    auto postIv = fdIv.post(tr, stIv);
    auto wrappedIv =
        fdIv.lazyWrap(postIv, addNsw, BitVectorWrapType::signedType(8));
    ASSERT_EQ(wrappedIv.disjuncts.size(), 2u);
  }

  // 2) K = 1 BVS<OctagonDomain> single-use ICmp deferral on unbounded
  //    `if ((int8)(x + 1) > x)` proves exact [-128, 126] on true and 127 on false!
  {
    auto *fnTy =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i8}, false);
    auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                      "k1_defer", module);
    auto *entry = llvm::BasicBlock::Create(context, "entry", fn);
    auto *tBB = llvm::BasicBlock::Create(context, "t", fn);
    auto *fBB = llvm::BasicBlock::Create(context, "f", fn);
    llvm::IRBuilder<> b(entry);
    auto *x = fn->getArg(0);
    auto *sum = b.CreateAdd(x, llvm::ConstantInt::get(i8, 1), "sum");
    auto *cmp = b.CreateICmpSGT(sum, x, "gt");
    b.CreateCondBr(cmp, tBB, fBB);
    b.SetInsertPoint(tBB);
    b.CreateRetVoid();
    b.SetInsertPoint(fBB);
    b.CreateRetVoid();

    BVS<OctagonDomain> bvs;
    using Dom = BVS<OctagonDomain>;
    auto postT = bvs.post(Transition::makeEdge(0, entry, tBB), bvs.top());
    auto postF = bvs.post(Transition::makeEdge(1, entry, fBB), bvs.top());
    ASSERT_FALSE(bvs.isBottom(postT));
    ASSERT_FALSE(bvs.isBottom(postF));
    EXPECT_EQ(Dom::queryInterval(postT, x), (Interval{-128, 126, false}));
    EXPECT_EQ(Dom::queryInterval(postT, sum), (Interval{-127, 127, false}));
    EXPECT_EQ(Dom::queryInterval(postT, cmp), Interval::point(1));
    EXPECT_EQ(Dom::queryInterval(postF, x), Interval::point(127));
    EXPECT_EQ(Dom::queryInterval(postF, sum), Interval::point(-128));
    EXPECT_EQ(Dom::queryInterval(postF, cmp), Interval::point(0));
  }

  // 3) Compound branch condition `and(icmp slt i8 %sum, 0, icmp sgt i8 %y, 0)`
  //    + SwitchInst with lazy unwrapped incoming PHI (%sum = 120 + 10 = -126).
  {
    auto *fnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                                         {i8, i8}, false);
    auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                      "compound_and_switch_phi", module);
    auto *entry = llvm::BasicBlock::Create(context, "entry", fn);
    auto *swBB = llvm::BasicBlock::Create(context, "sw", fn);
    auto *dest = llvm::BasicBlock::Create(context, "dest", fn);
    auto *other = llvm::BasicBlock::Create(context, "other", fn);
    llvm::IRBuilder<> b(entry);
    auto *x = fn->getArg(0);
    auto *y = fn->getArg(1);
    auto *sum = b.CreateAdd(x, llvm::ConstantInt::get(i8, 10), "sum");
    auto *c1 = b.CreateICmpSLT(sum, llvm::ConstantInt::get(i8, 0), "c1");
    auto *c2 = b.CreateICmpSGT(y, llvm::ConstantInt::get(i8, 0), "c2");
    auto *both = b.CreateAnd(c1, c2, "both");
    b.CreateCondBr(both, swBB, other);

    b.SetInsertPoint(swBB);
    auto *phi1 = b.CreatePHI(i8, 1, "phi1");
    phi1->addIncoming(sum, entry);
    auto *sum2 = b.CreateAdd(x, llvm::ConstantInt::get(i8, 15), "sum2"); // 135 -> -121
    auto *sw = b.CreateSwitch(y, other, 1);
    sw->addCase(llvm::ConstantInt::get(i8, 5), dest);

    b.SetInsertPoint(dest);
    auto *phi2 = b.CreatePHI(i8, 1, "phi2");
    phi2->addIncoming(sum2, swBB);
    b.CreateRetVoid();

    b.SetInsertPoint(other);
    b.CreateRetVoid();

    BVSFD<OctagonDomain, 2> dom;
    using Dom = BVSFD<OctagonDomain, 2>;
    auto st0 = dom.top();
    for (auto &d : st0.disjuncts) {
      OctagonDomain::refineInterval(d, x, Interval::point(120));
      OctagonDomain::refineInterval(d, y, Interval::point(5));
    }
    auto stSw = dom.post(Transition::makeEdge(0, entry, swBB), st0);
    ASSERT_FALSE(dom.isBottom(stSw));
    EXPECT_EQ(Dom::queryInterval(stSw, phi1), Interval::point(-126));

    auto stDest = dom.post(Transition::makeEdge(1, swBB, dest), stSw);
    ASSERT_FALSE(dom.isBottom(stDest));
    EXPECT_EQ(Dom::queryInterval(stDest, phi2), Interval::point(-121));
  }

  // 4) 64-bit Howell canonicality with 2^63 zero-divisor pivots & projection.
  {
    ModularEquationSystem s64;
    s64.width = 64;
    const uint64_t half = uint64_t{1} << 63;
    s64.coefficients = {{1, half + 1, 0}, {0, half, 1}, {0, 0, 2}};
    s64.constants = {5, 0, 0};
    auto h1 = ModularHowellForm::compute(s64);
    ASSERT_TRUE(h1.consistent);
    ModularEquationSystem s64Perm;
    s64Perm.width = 64;
    s64Perm.coefficients = {{0, 0, 2}, {0, half, 1}, {1, 1, 1}};
    s64Perm.constants = {0, 0, 5};
    auto h2 = ModularHowellForm::compute(s64Perm);
    ASSERT_TRUE(h2.consistent);
    EXPECT_EQ(h1.normalForm.coefficients, h2.normalForm.coefficients);
    EXPECT_EQ(h1.normalForm.constants, h2.normalForm.constants);
  }
}

TEST(PlasmaBitVectorExhaustiveSoundness,
     ExhaustiveFourBitMultiBlockLoopAndDiamondFixpointSoundness) {
  // Build a 4-bit multi-block CFG combining loop PHIs, signed/unsigned wrap,
  // diamond branches, switch, sdiv, lshr, sext, zext, and trunc:
  //   entry(x, y):
  //     br loop
  //   loop:
  //     i = phi [x, entry], [i_next, latch]
  //     acc = phi [y, entry], [acc_next, latch]
  //     cond = icmp slt i, 3
  //     br cond, body, exit
  //   body:
  //     i_inc = add i, 2         ; wraps mod 16!
  //     acc_upd = sub acc, i     ; wraps mod 16!
  //     is_neg = icmp slt i_inc, 0
  //     br is_neg, neg_br, pos_br
  //   neg_br:
  //     acc_n = add acc_upd, 5
  //     br latch
  //   pos_br:
  //     acc_p = lshr acc_upd, 1
  //     br latch
  //   latch:
  //     acc_next = phi [acc_n, neg_br], [acc_p, pos_br]
  //     i_next = add i_inc, 1
  //     br loop
  //   exit:
  //     z = zext i4 acc to i8
  //     s = sext i4 i to i8
  //     ret
  llvm::LLVMContext context;
  llvm::Module module("i4-cfg-fuzz", context);
  auto *i4 = llvm::IntegerType::get(context, 4);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *fnTy =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i4, i4}, false);
  auto *fn = llvm::Function::Create(fnTy, llvm::GlobalValue::ExternalLinkage,
                                    "i4_loop_cfg", module);
  auto *x = fn->getArg(0);
  auto *y = fn->getArg(1);

  auto *entry = llvm::BasicBlock::Create(context, "entry", fn);
  auto *loop = llvm::BasicBlock::Create(context, "loop", fn);
  auto *body = llvm::BasicBlock::Create(context, "body", fn);
  auto *negBr = llvm::BasicBlock::Create(context, "neg", fn);
  auto *posBr = llvm::BasicBlock::Create(context, "pos", fn);
  auto *latch = llvm::BasicBlock::Create(context, "latch", fn);
  auto *exitBB = llvm::BasicBlock::Create(context, "exit", fn);

  llvm::IRBuilder<> b(entry);
  b.CreateBr(loop);

  b.SetInsertPoint(loop);
  auto *phiI = b.CreatePHI(i4, 2, "i");
  auto *phiAcc = b.CreatePHI(i4, 2, "acc");
  auto *loopCond = b.CreateICmpSLT(phiI, llvm::ConstantInt::get(i4, 3), "lc");
  b.CreateCondBr(loopCond, body, exitBB);

  b.SetInsertPoint(body);
  auto *iInc = b.CreateAdd(phiI, llvm::ConstantInt::get(i4, 2), "i_inc");
  auto *accUpd = b.CreateSub(phiAcc, phiI, "acc_upd");
  auto *isNeg = b.CreateICmpSLT(iInc, llvm::ConstantInt::get(i4, 0), "is_neg");
  b.CreateCondBr(isNeg, negBr, posBr);

  b.SetInsertPoint(negBr);
  auto *accN = b.CreateAdd(accUpd, llvm::ConstantInt::get(i4, 5), "acc_n");
  b.CreateBr(latch);

  b.SetInsertPoint(posBr);
  auto *accP = b.CreateLShr(accUpd, llvm::ConstantInt::get(i4, 1), "acc_p");
  b.CreateBr(latch);

  b.SetInsertPoint(latch);
  auto *accNext = b.CreatePHI(i4, 2, "acc_next");
  accNext->addIncoming(accN, negBr);
  accNext->addIncoming(accP, posBr);
  auto *iNext = b.CreateAdd(iInc, llvm::ConstantInt::get(i4, 1), "i_next");
  b.CreateBr(loop);

  phiI->addIncoming(x, entry);
  phiI->addIncoming(iNext, latch);
  phiAcc->addIncoming(y, entry);
  phiAcc->addIncoming(accNext, latch);

  b.SetInsertPoint(exitBB);
  auto *zAcc = b.CreateZExt(phiAcc, i8, "z_acc");
  auto *sI = b.CreateSExt(phiI, i8, "s_i");
  b.CreateRetVoid();

  // Compute exact reachable concrete values at `exitBB` across ALL 256 (x, y)
  // initial 4-bit inputs (bounded to 16 iterations, enough to visit full 4-bit
  // cycle).
  std::set<std::tuple<int64_t, int64_t, int64_t, int64_t>> exitConcrete;
  for (uint64_t xv = 0; xv < 16; ++xv) {
    for (uint64_t yv = 0; yv < 16; ++yv) {
      uint64_t iv = xv, accv = yv;
      for (unsigned step = 0; step < 16; ++step) {
        const int64_t si = signExtendSmall(iv, 4);
        if (!(si < 3)) {
          exitConcrete.insert({si, signExtendSmall(accv, 4),
                               static_cast<int64_t>(accv), si});
          break;
        }
        const uint64_t iIncV = (iv + 2) & 15u;
        const uint64_t accUpdV = (accv - iv) & 15u;
        uint64_t accNextV = 0;
        if (signExtendSmall(iIncV, 4) < 0)
          accNextV = (accUpdV + 5) & 15u;
        else
          accNextV = accUpdV >> 1;
        iv = (iIncV + 1) & 15u;
        accv = accNextV;
      }
    }
  }
  ASSERT_FALSE(exitConcrete.empty());

  const Transition eEntryLoop = Transition::makeEdge(0, entry, loop);
  const Transition eLoopBody = Transition::makeEdge(1, loop, body);
  const Transition eLoopExit = Transition::makeEdge(2, loop, exitBB);
  const Transition eBodyNeg = Transition::makeEdge(3, body, negBr);
  const Transition eBodyPos = Transition::makeEdge(4, body, posBr);
  const Transition eNegLatch = Transition::makeEdge(5, negBr, latch);
  const Transition ePosLatch = Transition::makeEdge(6, posBr, latch);
  const Transition eLatchLoop = Transition::makeEdge(7, latch, loop);
  const Transition eExitRet = Transition::makeEdge(8, exitBB, nullptr);

  auto verifyFixpointSoundness = [&](auto &dom, bool isUnsignedDomain) {
    using Dom = std::decay_t<decltype(dom)>;
    using St = typename Dom::State;

    // Standard chaotic fixpoint iteration with widening at `loop`.
    St sLoop = dom.post(eEntryLoop, dom.top());
    for (unsigned iter = 0; iter < 16; ++iter) {
      St sBody = dom.post(eLoopBody, sLoop);
      St sNeg = dom.post(eBodyNeg, sBody);
      St sPos = dom.post(eBodyPos, sBody);
      St sLatch = dom.join(dom.post(eNegLatch, sNeg), dom.post(ePosLatch, sPos));
      St back = dom.post(eLatchLoop, sLatch);
      St joined = dom.join(sLoop, back);
      if (dom.leq(joined, sLoop))
        break;
      sLoop = (iter >= 2) ? dom.widen(sLoop, joined) : joined;
    }

    St sExit = dom.post(eExitRet, dom.post(eLoopExit, sLoop));
    ASSERT_FALSE(dom.isBottom(sExit));

    auto querySigned = [&](const llvm::Value *v) -> Interval {
      if constexpr (std::is_same_v<Dom, BitVectorInequalityDomain>) {
        return machine_integer::fromRange(sExit.second.getRange(v));
      } else if constexpr (std::is_same_v<Dom,
                                          BitVectorMemoryInequalityDomain>) {
        return machine_integer::fromRange(sExit.second.getRange(v));
      } else {
        (void)isUnsignedDomain;
        return Dom::queryInterval(sExit, v);
      }
    };

    const Interval ivI = querySigned(phiI);
    const Interval ivAcc = querySigned(phiAcc);
    const Interval ivZ = querySigned(zAcc);
    const Interval ivS = querySigned(sI);

    // Every single concrete exit tuple MUST lie inside the abstract fixpoint!
    for (const auto &tup : exitConcrete) {
      EXPECT_TRUE(intervalContains(ivI, std::get<0>(tup)));
      EXPECT_TRUE(intervalContains(ivAcc, std::get<1>(tup)));
      EXPECT_TRUE(intervalContains(ivZ, std::get<2>(tup)));
      EXPECT_TRUE(intervalContains(ivS, std::get<3>(tup)));
    }
    // Precision sanity check: at exit, `i >= 3` (since loop exited `i < 3`)
    // and `zext i4 acc` lies in `[0, 15]`.
    EXPECT_TRUE(ivI.lo && *ivI.lo >= 3);
    EXPECT_TRUE(ivZ.lo && *ivZ.lo >= 0 && ivZ.hi && *ivZ.hi <= 15);
  };

  BVS<OctagonDomain> bvsOct;
  BVSFD<OctagonDomain, 2> fdOct;
  BVSFD<ZoneDomain, 2> fdZone;
  BVSFD<PackedOctagonDomain, 2> fdPOct;
  BVSFD<IntervalDomain, 2> fdIv;
  BitVectorInequalityDomain bvi;
  BitVectorMemoryInequalityDomain bvmi;

  verifyFixpointSoundness(bvsOct, false);
  verifyFixpointSoundness(fdOct, false);
  verifyFixpointSoundness(fdZone, false);
  verifyFixpointSoundness(fdPOct, false);
  verifyFixpointSoundness(fdIv, false);
  verifyFixpointSoundness(bvi, true);
  verifyFixpointSoundness(bvmi, true);
}
