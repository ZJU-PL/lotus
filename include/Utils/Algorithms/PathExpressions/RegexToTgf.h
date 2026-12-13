//===-- PathExpressions/RegexToTgf.h - Regex syntax tree to TGF -----------===//
//
// Converts a regex syntax tree into a string in Trivial Graph Format (TGF).
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Utils/Algorithms/PathExpressions/Regex.h"

#include <charconv>
#include <string>
#include <string_view>

namespace lotus {
namespace pathexpressions {

template <typename L>
class RegexToTgf : public IRegexVisitor<L, RegexToTgf<L> &, std::nullptr_t> {
public:
  static std::string apply(const RegexRef<L> &regex) {
    RegexToTgf<L> v;
    regex->accept(v, nullptr);
    return v.toString();
  }

  RegexToTgf<L> &visit(const Union<L> &re, std::nullptr_t) override {
    const int thisId = addNode("∪");
    addLeftEdge(thisId, nextNodeId_);
    re.getFirst()->accept(*this, nullptr);
    addRightEdge(thisId, nextNodeId_);
    re.getSecond()->accept(*this, nullptr);
    return *this;
  }

  RegexToTgf<L> &visit(const Concatenation<L> &re, std::nullptr_t) override {
    const int thisId = addNode("·");
    addLeftEdge(thisId, nextNodeId_);
    re.getFirst()->accept(*this, nullptr);
    addRightEdge(thisId, nextNodeId_);
    re.getSecond()->accept(*this, nullptr);
    return *this;
  }

  RegexToTgf<L> &visit(const Star<L> &re, std::nullptr_t) override {
    const int thisId = addNode("*");
    addLeftEdge(thisId, nextNodeId_);
    re.getInner()->accept(*this, nullptr);
    return *this;
  }

  RegexToTgf<L> &visit(const Literal<L> &re, std::nullptr_t) override {
    appendInt(nodeList_, nextNodeId_);
    nodeList_.push_back(' ');
    re.appendToString(nodeList_);
    nodeList_.push_back('\n');
    ++nextNodeId_;
    return *this;
  }

  RegexToTgf<L> &visit(const Epsilon<L> &, std::nullptr_t) override {
    addNode("ε");
    return *this;
  }

  RegexToTgf<L> &visit(const EmptySet<L> &, std::nullptr_t) override {
    addNode("∅");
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

  int addNode(std::string_view label) {
    appendInt(nodeList_, nextNodeId_);
    nodeList_.push_back(' ');
    nodeList_.append(label);
    nodeList_.push_back('\n');
    return nextNodeId_++;
  }

  void addEdge(const int sourceId, const int targetId, std::string_view label) {
    appendInt(edgeList_, sourceId);
    edgeList_.push_back(' ');
    appendInt(edgeList_, targetId);
    edgeList_.push_back(' ');
    edgeList_.append(label);
    edgeList_.push_back('\n');
  }

  void addLeftEdge(const int sourceId, const int targetId) {
    addEdge(sourceId, targetId, "0");
  }

  void addRightEdge(const int sourceId, const int targetId) {
    addEdge(sourceId, targetId, "1");
  }
};

} // namespace pathexpressions
} // namespace lotus

