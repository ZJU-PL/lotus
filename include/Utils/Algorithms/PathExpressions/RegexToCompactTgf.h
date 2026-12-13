//===-- PathExpressions/RegexToCompactTgf.h - Compressed regex TGF --------===//
//
// Like RegexToTgf, but compresses nested unions/concatenations into a single
// node with multiple children (lossy w.r.t. parenthesization).
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Utils/Algorithms/PathExpressions/Regex.h"

#include <charconv>
#include <string>
#include <string_view>

namespace lotus {
namespace pathexpressions {

namespace detail {
template <typename L> struct RegexToCompactTgfArg {
  RegexToCompactTgfArg(const int parentId, const IRegex<L> &parent)
      : parentId_(parentId), parentKind_(parent.getKind()) {}
  int parentId_;
  RegexKind parentKind_;
  int childOffset_ = 0;
};
} // namespace detail

template <typename L>
class RegexToCompactTgf
    : public IRegexVisitor<L, RegexToCompactTgf<L> &,
                           detail::RegexToCompactTgfArg<L> *> {
public:
  using Arg = detail::RegexToCompactTgfArg<L>;

  static std::string apply(const RegexRef<L> &regex) {
    RegexToCompactTgf<L> v;
    regex->accept(v, static_cast<Arg *>(nullptr));
    return v.toString();
  }

  RegexToCompactTgf<L> &visit(const Union<L> &re, Arg *arg) override {
    return visitAndCompact("∪", re, arg, re.getFirst(), re.getSecond());
  }

  RegexToCompactTgf<L> &visit(const Concatenation<L> &re, Arg *arg) override {
    return visitAndCompact("·", re, arg, re.getFirst(), re.getSecond());
  }

  RegexToCompactTgf<L> &visit(const Star<L> &re, Arg *arg) override {
    const int starId = addNodeLinkedToParent("*", arg);
    Arg childArg(starId, re);
    re.getInner()->accept(*this, &childArg);
    return *this;
  }

  RegexToCompactTgf<L> &visit(const Literal<L> &re, Arg *arg) override {
    linkNextNodeToParent(arg);
    appendInt(nodeList_, nextNodeId_);
    nodeList_.push_back(' ');
    re.appendToString(nodeList_);
    nodeList_.push_back('\n');
    ++nextNodeId_;
    return *this;
  }

  RegexToCompactTgf<L> &visit(const Epsilon<L> &, Arg *arg) override {
    addNodeLinkedToParent("ε", arg);
    return *this;
  }

  RegexToCompactTgf<L> &visit(const EmptySet<L> &, Arg *arg) override {
    addNodeLinkedToParent("∅", arg);
    return *this;
  }

  std::string toString() const {
    std::string out;
    out.reserve(nodeList_.size() + 2 + edgeList_.size());
    out.append(nodeList_);
    out.append("#\n", 2);
    out.append(edgeList_);
    return out;
  }

private:
  int nextNodeId_ = 0;
  std::string nodeList_;
  std::string edgeList_;

  static void appendInt(std::string &out, const int val) {
    char buf[16];
    auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), val);
    out.append(buf, ptr);
  }

  void addEdge(const int sourceId, const int targetId, const int label) {
    appendInt(edgeList_, sourceId);
    edgeList_.push_back(' ');
    appendInt(edgeList_, targetId);
    edgeList_.push_back(' ');
    appendInt(edgeList_, label);
    edgeList_.push_back('\n');
  }

  void linkNextNodeToParent(Arg *arg) {
    if (!arg)
      return;
    addEdge(arg->parentId_, nextNodeId_, arg->childOffset_);
    ++arg->childOffset_;
  }

  int addNodeLinkedToParent(std::string_view label, Arg *arg) {
    linkNextNodeToParent(arg);
    appendInt(nodeList_, nextNodeId_);
    nodeList_.push_back(' ');
    nodeList_.append(label);
    nodeList_.push_back('\n');
    return nextNodeId_++;
  }

  RegexToCompactTgf<L> &visitAndCompact(std::string_view nodeLabel,
                                        const IRegex<L> &node, Arg *arg,
                                        const RegexRef<L> &leftChild,
                                        const RegexRef<L> &rightChild) {
    Arg childArg(0, node);
    Arg *childArgPtr = arg;
    if (!arg || node.getKind() != arg->parentKind_) {
      const int nodeId = addNodeLinkedToParent(nodeLabel, arg);
      childArg = Arg(nodeId, node);
      childArgPtr = &childArg;
    }

    leftChild->accept(*this, childArgPtr);
    rightChild->accept(*this, childArgPtr);
    return *this;
  }
};

} // namespace pathexpressions
} // namespace lotus

