#include "Dataflow/APA/Core/AbstractDomain.h"
#include "Dataflow/APA/Domains/AffineRelationDomain.h"
#include "Dataflow/APA/Domains/AvailableExpressionsDomain.h"
#include "Dataflow/APA/Domains/ConstantPropagationDomain.h"
#include "Dataflow/APA/Domains/KnownBitsDomain.h"
#include "Dataflow/APA/Domains/LocksetDomain.h"
#include "Dataflow/APA/Domains/NonNullDomain.h"
#include "Dataflow/APA/Domains/ReachabilityDomain.h"
#include "Dataflow/APA/Domains/ReachingDefinitionsDomain.h"
#include "Dataflow/APA/Domains/SignDomain.h"
#include "Dataflow/APA/Domains/UninitializedVariablesDomain.h"

#include <cstdint>

#include <gtest/gtest.h>

namespace {

template <typename DomainT>
void expectJoinSemilatticeLaws(const DomainT &Domain,
                               const typename DomainT::value_type &X,
                               const typename DomainT::value_type &Y,
                               const typename DomainT::value_type &Z) {
  const auto Bottom = Domain.bottom();
  EXPECT_TRUE(Domain.equal(Domain.join(Bottom, X), X));
  EXPECT_TRUE(Domain.equal(Domain.join(X, Bottom), X));
  EXPECT_TRUE(Domain.equal(Domain.join(X, X), X));
  EXPECT_TRUE(Domain.equal(Domain.join(X, Y), Domain.join(Y, X)));
  EXPECT_TRUE(Domain.equal(Domain.join(Domain.join(X, Y), Z),
                           Domain.join(X, Domain.join(Y, Z))));
}

TEST(APADomain, ReachabilitySatisfiesJoinSemilatticeLaws) {
  elimination::ReachabilityDomain Domain;
  expectJoinSemilatticeLaws(Domain, false, true, false);
}

TEST(APADomain, UnionSetSatisfiesJoinSemilatticeLaws) {
  elimination::ReachingDefinitionsDomain Domain;
  elimination::ReachingDefinitionsFact X;
  elimination::ReachingDefinitionsFact Y;
  elimination::ReachingDefinitionsFact Z;
  auto *A = reinterpret_cast<const llvm::Value *>(std::uintptr_t{1});
  auto *B = reinterpret_cast<const llvm::Value *>(std::uintptr_t{2});
  X.insert(A);
  Y.insert(B);
  Z.insert(A);
  Z.insert(B);
  expectJoinSemilatticeLaws(Domain, X, Y, Z);
}

TEST(APADomain, MustSetUsesUniverseAsBottomAndIntersectionAsJoin) {
  elimination::ExpressionKey A;
  A.Opcode = 1;
  elimination::ExpressionKey B;
  B.Opcode = 2;
  elimination::AvailableExpressionsFact Universe{A, B};
  elimination::AvailableExpressionsDomain Domain(Universe);
  elimination::AvailableExpressionsFact OnlyA{A};
  elimination::AvailableExpressionsFact OnlyB{B};

  EXPECT_TRUE(Domain.equal(Domain.bottom(), Universe));
  EXPECT_TRUE(Domain.equal(Domain.join(Universe, OnlyA), OnlyA));
  EXPECT_TRUE(Domain.join(OnlyA, OnlyB).empty());
  expectJoinSemilatticeLaws(Domain, Universe, OnlyA, OnlyB);
}

TEST(APADomain, ConstantPropagationTreatsMissingUnknownAsBottom) {
  elimination::ConstantPropagationDomain Domain;
  auto *Key = reinterpret_cast<const llvm::Value *>(std::uintptr_t{1});
  elimination::ConstantPropagationMap Unknown;
  elimination::ConstantPropagationMap Overdefined{
      {Key, elimination::ConstantPropagationValue::getOverdefined()}};

  EXPECT_TRUE(
      Domain.equal(Domain.join(Domain.bottom(), Overdefined), Overdefined));
  expectJoinSemilatticeLaws(Domain, Unknown, Overdefined, Unknown);
}

TEST(APADomain, SignDomainSatisfiesJoinSemilatticeLaws) {
  elimination::SignDomain Domain;
  auto *Key = reinterpret_cast<const llvm::Value *>(std::uintptr_t{1});
  elimination::SignMap Negative{{Key, elimination::SignValue::negative()}};
  elimination::SignMap Positive{{Key, elimination::SignValue::positive()}};
  elimination::SignMap Either{{Key, elimination::SignValue::nonZero()}};
  expectJoinSemilatticeLaws(Domain, Negative, Positive, Either);
}

TEST(APADomain, KnownBitsDomainSatisfiesJoinSemilatticeLaws) {
  elimination::KnownBitsDomain Domain;
  auto *Key = reinterpret_cast<const llvm::Value *>(std::uintptr_t{1});
  auto *Other = reinterpret_cast<const llvm::Value *>(std::uintptr_t{2});
  elimination::KnownBitsState EvenZero{
      {Key, elimination::KnownBitsValue::constant(32, 4)}};
  elimination::KnownBitsState EvenSix{
      {Key, elimination::KnownBitsValue::constant(32, 6)}};
  elimination::KnownBitsState Odd{
      {Key, elimination::KnownBitsValue::constant(32, 5)},
      {Other, elimination::KnownBitsValue::unknown(8)}};

  expectJoinSemilatticeLaws(Domain, EvenZero, EvenSix, Odd);

  const auto JoinedEvens = Domain.join(EvenZero, EvenSix);
  const auto *JoinedVal = JoinedEvens.lookup(Key);
  ASSERT_NE(JoinedVal, nullptr);
  EXPECT_EQ(JoinedVal->zeroMask(), llvm::APInt(32, ~6u));
  EXPECT_EQ(JoinedVal->oneMask(), llvm::APInt(32, 4u));

  // Mismatched bitwidths join cleanly and associatively to TopAny.
  const auto W8 = elimination::KnownBitsValue::constant(8, 3);
  const auto W32 = elimination::KnownBitsValue::constant(32, 3);
  const auto W16 = elimination::KnownBitsValue::constant(16, 3);
  EXPECT_EQ(elimination::KnownBitsValue::join(
                elimination::KnownBitsValue::join(W8, W32), W16),
            elimination::KnownBitsValue::topAny());
  EXPECT_EQ(elimination::KnownBitsValue::join(
                W8, elimination::KnownBitsValue::join(W32, W16)),
            elimination::KnownBitsValue::topAny());

  // Conflicting bit constraints meet to Bottom.
  const auto EvenMask = elimination::KnownBitsValue::fromMasks(
      llvm::APInt(32, 1), llvm::APInt(32, 0));
  const auto OddMask = elimination::KnownBitsValue::fromMasks(
      llvm::APInt(32, 0), llvm::APInt(32, 1));
  EXPECT_TRUE(elimination::KnownBitsValue::meet(EvenMask, OddMask).isBottom());
}

TEST(APADomain, UninitializedVariablesIsAMayUnionDomain) {
  elimination::UninitializedVariablesDomain Domain;
  elimination::UninitializedVariablesFact X;
  elimination::UninitializedVariablesFact Y;
  auto *A = reinterpret_cast<llvm::Value *>(std::uintptr_t{1});
  auto *B = reinterpret_cast<llvm::Value *>(std::uintptr_t{2});
  X.insert(A);
  Y.insert(B);
  expectJoinSemilatticeLaws(Domain, X, Y, Domain.join(X, Y));
}

TEST(APADomain, IndexedFactsKeepCopiesIndependentAfterMutation) {
  elimination::ReachingDefinitionsFact Original;
  for (std::uintptr_t I = 1; I <= 70; ++I)
    Original.insert(reinterpret_cast<const llvm::Value *>(I));

  auto Copy = Original;
  auto *First = reinterpret_cast<const llvm::Value *>(std::uintptr_t{1});
  auto *Extra = reinterpret_cast<const llvm::Value *>(std::uintptr_t{71});
  Copy.erase(First);
  Copy.insert(Extra);

  EXPECT_EQ(Original.count(First), 1u);
  EXPECT_EQ(Original.count(Extra), 0u);
  EXPECT_EQ(Copy.count(First), 0u);
  EXPECT_EQ(Copy.count(Extra), 1u);

  elimination::ConstantPropagationMap Constants;
  Constants.set(First, elimination::ConstantPropagationValue::getOverdefined());
  auto ConstantsCopy = Constants;
  ConstantsCopy.erase(First);
  EXPECT_EQ(Constants.count(First), 1u);
  EXPECT_EQ(ConstantsCopy.count(First), 0u);
}

TEST(StandardDomainTest, IndexedSetSparseChunkTransitionsAndOps) {
  auto U = elimination::IndexedSet<const llvm::Value *>::makeUniverse();
  std::vector<const llvm::Value *> Vals;
  for (std::uintptr_t I = 1; I <= 4096; ++I) {
    auto *V = reinterpret_cast<const llvm::Value *>(I);
    Vals.push_back(V);
    U->intern(V);
  }

  elimination::IndexedSet<const llvm::Value *> S(U);
  const std::size_t SparseIdxs[] = {5, 300, 600, 900, 1200, 1500, 3500, 4090};
  for (std::size_t Idx : SparseIdxs)
    S.setIndex(Idx);
  EXPECT_EQ(S.size(), 8u);
  for (std::size_t Idx : SparseIdxs)
    EXPECT_TRUE(S.testIndex(Idx));

  // Mutate a shared copy to add another high chunk (forces COW + reallocation).
  auto SharedCopy = S;
  SharedCopy.setIndex(2500);
  EXPECT_EQ(S.size(), 8u);
  EXPECT_FALSE(S.testIndex(2500));
  EXPECT_EQ(SharedCopy.size(), 9u);
  for (std::size_t Idx : SparseIdxs)
    EXPECT_TRUE(SharedCopy.testIndex(Idx));
  EXPECT_TRUE(SharedCopy.testIndex(2500));

  // Erase all chunks except chunk 0 -> demotes back to inline chunk 0.
  for (std::size_t Idx : {300, 600, 900, 1200, 1500, 2500, 3500, 4090})
    SharedCopy.resetIndex(Idx);
  EXPECT_EQ(SharedCopy.size(), 1u);
  EXPECT_TRUE(SharedCopy.testIndex(5));

  elimination::IndexedSet<const llvm::Value *> InlineExpected(U);
  InlineExpected.setIndex(5);
  EXPECT_EQ(SharedCopy, InlineExpected);
  EXPECT_EQ(*SharedCopy.begin(), Vals[5]);

  // applyGenKill / filter / joinUnion / joinIntersection / subtract /
  // IndexedIntersectionDomain bottom cache across sparse and dense sets.
  elimination::IndexedIntersectionDomain<const llvm::Value *> InterDom(U);
  auto Full = InterDom.bottom();
  EXPECT_EQ(Full.size(), 4096u);
  auto Full2 = InterDom.bottom();
  EXPECT_EQ(Full, Full2);

  elimination::IndexedSet<const llvm::Value *> Kill(U);
  Kill.setIndex(300);
  Kill.setIndex(3500);
  elimination::IndexedSet<const llvm::Value *> Gen(U);
  Gen.setIndex(2000);
  auto AfterGK =
      elimination::IndexedSet<const llvm::Value *>::applyGenKill(S, Kill, Gen);
  EXPECT_EQ(AfterGK.size(), 7u);
  EXPECT_FALSE(AfterGK.testIndex(300));
  EXPECT_FALSE(AfterGK.testIndex(3500));
  EXPECT_TRUE(AfterGK.testIndex(2000));
  EXPECT_TRUE(AfterGK.testIndex(4090));

  EXPECT_EQ(InterDom.join(Full, AfterGK), AfterGK);
  EXPECT_EQ(InterDom.join(AfterGK, Full), AfterGK);

  auto Filtered =
      elimination::IndexedSet<const llvm::Value *>::filter(Full, AfterGK);
  EXPECT_EQ(Filtered, AfterGK);

  auto Unchanged = elimination::IndexedSet<const llvm::Value *>::applyGenKill(
      AfterGK, Kill, Gen);
  EXPECT_EQ(Unchanged, AfterGK);
}

static_assert(
    elimination::IsAPAAbstractDomain<elimination::ReachabilityDomain>::value,
    "reachability must satisfy the APA domain contract");
static_assert(elimination::IsAPAAbstractDomain<
                  elimination::AvailableExpressionsDomain>::value,
              "available expressions must satisfy the APA domain contract");
static_assert(elimination::IsAPAAbstractDomain<
                  elimination::ConstantPropagationDomain>::value,
              "constant propagation must satisfy the APA domain contract");
static_assert(
    elimination::IsAPAAbstractDomain<elimination::AffineRelationDomain>::value,
    "affine relations must satisfy the APA domain contract");
static_assert(
    elimination::IsAPAAbstractDomain<elimination::LocksetDomain>::value,
    "lockset must satisfy the APA domain contract");
static_assert(
    elimination::IsAPAAbstractDomain<elimination::NonNullDomain>::value,
    "nonnull must satisfy the APA domain contract");
static_assert(elimination::IsAPAAbstractDomain<
                  elimination::ReachingDefinitionsDomain>::value,
              "reaching definitions must satisfy the APA domain contract");
static_assert(elimination::IsAPAAbstractDomain<elimination::SignDomain>::value,
              "sign must satisfy the APA domain contract");
static_assert(
    elimination::IsAPAAbstractDomain<elimination::KnownBitsDomain>::value,
    "known bits must satisfy the APA domain contract");
static_assert(elimination::IsAPAAbstractDomain<
                  elimination::UninitializedVariablesDomain>::value,
              "uninitialized variables must satisfy the APA domain contract");
} // namespace
