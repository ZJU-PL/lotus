#pragma once

#include "Utils/Formats/pcomb/Parser/Parser.h"

#include <llvm/ADT/StringRef.h>

namespace pcomb {

// StringParser matches a string and returns that string as its attribute
class StringParser final : public Parser<llvm::StringRef> {
private:
  using StringView = llvm::StringRef;
  StringView pattern;

public:
  using OutputType = StringView;
  using ResultType = typename Parser<StringView>::ResultType;

  StringParser(StringView s) : pattern(s) {}

  ResultType parse(const InputStream &input) const override {
    const auto view = input.getStringRef();
    if (view.startswith(pattern))
      return ResultType(input.consume(pattern.size()),
                        view.take_front(pattern.size()));
    return ResultType(input);
  }
};

inline StringParser str(const llvm::StringRef &s) { return StringParser(s); }

} // namespace pcomb

