#include "Analysis/CallGraph/Resolvers/VTA/TypePropagator.h"
#include "Analysis/CallGraph/Resolvers/VTA/TypeAssignmentGraph.h"

#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/IR/Function.h"

namespace lotus::vta {

TypeAssignment propagateTypes(const TypeAssignmentGraph &TAG,
                              const SCCHolder &SCCs,
                              const SCCDependencyGraph &Deps,
                              const SCCOrder &Order) {
  TypeAssignment Ret;
  const size_t NumSCCs = SCCs.size();
  Ret.TypesPerSCC.resize(NumSCCs);
  if (NumSCCs == 0 || TAG.TypeEntryPoints.empty()) {
    return Ret;
  }

  // Assign dense integer IDs to all distinct TypeInfoTy values so propagation
  // runs with word-parallel BitVector bitwise ORs instead of hash-set merges.
  llvm::DenseMap<TypeInfoTy, unsigned> TypeToId;
  std::vector<TypeInfoTy> IdToType;
  for (const auto &[Node, Types] : TAG.TypeEntryPoints) {
    (void)Node;
    for (TypeInfoTy Ty : Types) {
      auto [It, Inserted] =
          TypeToId.try_emplace(Ty, static_cast<unsigned>(IdToType.size()));
      if (Inserted) {
        IdToType.push_back(Ty);
      }
    }
  }

  const unsigned NumTypes = static_cast<unsigned>(IdToType.size());
  if (NumTypes == 0) {
    return Ret;
  }

  std::vector<llvm::BitVector> BitsPerSCC(NumSCCs);
  for (const auto &[Node, Types] : TAG.TypeEntryPoints) {
    if (Node < SCCs.SCCOfNode.size()) {
      const uint32_t SCC = SCCs.SCCOfNode[Node];
      if (SCC < NumSCCs && !Types.empty()) {
        auto &Bits = BitsPerSCC[SCC];
        if (Bits.empty()) {
          Bits.resize(NumTypes, false);
        }
        for (TypeInfoTy Ty : Types) {
          Bits.set(TypeToId.lookup(Ty));
        }
      }
    }
  }

  for (uint32_t CurrSCC : Order.SCCIds) {
    if (CurrSCC >= NumSCCs || BitsPerSCC[CurrSCC].empty() ||
        CurrSCC >= Deps.ChildrenOfSCC.size()) {
      continue;
    }
    const auto &SrcBits = BitsPerSCC[CurrSCC];
    for (uint32_t Succ : Deps.ChildrenOfSCC[CurrSCC]) {
      if (Succ >= NumSCCs) {
        continue;
      }
      auto &DstBits = BitsPerSCC[Succ];
      if (DstBits.empty()) {
        DstBits = SrcBits;
      } else {
        DstBits |= SrcBits;
      }
    }
  }

  for (size_t SCC = 0; SCC < NumSCCs; ++SCC) {
    const auto &Bits = BitsPerSCC[SCC];
    if (Bits.empty()) {
      continue;
    }
    auto &OutSet = Ret.TypesPerSCC[SCC];
    for (int Bit : Bits.set_bits()) {
      OutSet.insert(IdToType[static_cast<size_t>(Bit)]);
    }
  }

  return Ret;
}

void TypeAssignment::print(llvm::raw_ostream &OS,
                           const TypeAssignmentGraph &TAG,
                           const SCCHolder &SCCs) {
  OS << "digraph TypeAssignment {\n";
  for (size_t Ctr = 0; Ctr < TypesPerSCC.size(); ++Ctr) {
    OS << "  SCC " << Ctr << ": { ";
    for (auto Ty : TypesPerSCC[Ctr]) {
      if (const auto *Fun = Ty.dyn_cast<const llvm::Function *>()) {
        OS << "fun:" << Fun->getName() << " ";
      } else if (const auto *DITy = Ty.dyn_cast<const llvm::DIType *>()) {
        OS << "type:" << DITy->getName() << " ";
      }
    }
    OS << "}\n";
  }
  OS << "}\n";
}

} // namespace lotus::vta
