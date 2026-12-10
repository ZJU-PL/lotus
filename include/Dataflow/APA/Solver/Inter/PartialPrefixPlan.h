#pragma once

#include "Dataflow/APA/Core/PathExpr.h"

#include <cstddef>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace elimination::detail {

// Only nodes evaluated at the procedure's entry fact get a slot. A concat's
// right operand sees the left result, so it stays with the fact interpreter.
template <typename TransferT> class PartialPrefixPlan final {
  using Factory = PathExprFactory<TransferT>;
  using Expr = typename Factory::Expr;
  using Kind = typename Factory::Kind;

public:
  using Ref = typename Factory::Ref;

  static std::optional<PartialPrefixPlan> prepare(const std::vector<Ref> &Roots) {
    PartialPrefixPlan Plan;
    std::unordered_map<const Expr *, std::size_t> Slots;
    std::vector<std::pair<Ref, bool>> Pending;
    Plan.Queries.reserve(Roots.size());
    for (const auto &Root : Roots) {
      Pending.emplace_back(Root, false);
      while (!Pending.empty()) {
        auto [Node, Expanded] = std::move(Pending.back());
        Pending.pop_back();
        if (!Node)
          return std::nullopt;
        if (Slots.find(Node.get()) != Slots.end())
          continue;

        const bool Union = Node->K == Kind::Union;
        const bool Concat = Node->K == Kind::Concat;
        if (!Expanded && (Union || Concat)) {
          Pending.emplace_back(Node, true);
          if (Union)
            Pending.emplace_back(Node->R, false);
          Pending.emplace_back(Node->L, false);
          continue;
        }

        const auto Slot = Plan.Operations.size();
        Operation Op{Node->K, {}, 0, 0, Slot};
        if (Union || Concat) {
          Op.Left = Slots.at(Node->L.get());
          Plan.Operations[Op.Left].LastUse = Slot;
          if (Union) {
            Op.Right = Slots.at(Node->R.get());
            Plan.Operations[Op.Right].LastUse = Slot;
          } else {
            if (!Node->R)
              return std::nullopt;
            Op.Operand = Node->R;
            Plan.Delegated += Node->R->K != Kind::Atom;
          }
        } else {
          Op.Operand = Node;
          Plan.Delegated += Node->K == Kind::Star;
        }
        Slots.emplace(Node.get(), Slot);
        Plan.Operations.push_back(std::move(Op));
      }
      Plan.Queries.push_back(Slots.at(Root.get()));
    }
    for (const auto Slot : Plan.Queries)
      Plan.Operations[Slot].LastUse = Plan.Operations.size();
    return Plan;
  }

  std::size_t slotCount() const { return Operations.size(); }
  std::size_t delegatedOperations() const { return Delegated; }

  template <typename Fact, typename EvalLeaf, typename Join, typename Emit>
  void evaluate(const Fact &Entry, EvalLeaf &&Eval, Join &&Merge, Emit &&Output,
                std::vector<std::optional<Fact>> &Values) const {
    compute(Entry, Eval, Merge, Values);
    for (const auto Slot : Queries)
      Output(*Values[Slot]);
  }

  // Roots remain live after compute and are indexed in preparation order.
  template <typename Fact>
  const Fact &queryValue(std::size_t Index,
                         const std::vector<std::optional<Fact>> &Values) const {
    return *Values[Queries[Index]];
  }

  template <typename Fact, typename EvalLeaf, typename Join>
  void compute(const Fact &Entry, EvalLeaf &&Eval, Join &&Merge,
               std::vector<std::optional<Fact>> &Values) const {
    Values.resize(Operations.size());
    auto Release = [&](std::size_t Input, std::size_t Use) {
      if (Operations[Input].LastUse == Use)
        Values[Input].reset();
    };
    for (std::size_t Slot = 0; Slot < Operations.size(); ++Slot) {
      const auto &Op = Operations[Slot];
      if (Op.Type == Kind::Union) {
        Values[Slot].emplace(Merge(*Values[Op.Left], *Values[Op.Right]));
        Release(Op.Left, Slot);
        Release(Op.Right, Slot);
      } else if (Op.Type == Kind::Concat) {
        Values[Slot].emplace(Eval(Op.Operand, *Values[Op.Left]));
        Release(Op.Left, Slot);
      } else {
        Values[Slot].emplace(Eval(Op.Operand, Entry));
      }
    }
  }

private:
  struct Operation {
    Kind Type;
    Ref Operand;
    std::size_t Left, Right, LastUse;
  };
  std::vector<Operation> Operations;
  std::vector<std::size_t> Queries;
  std::size_t Delegated = 0;
};

} // namespace elimination::detail
