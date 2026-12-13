#pragma once

#include "Utils/Formats/pcomb/Parser/Parser.h"

#include <regex>

#include <llvm/ADT/StringRef.h>

namespace pcomb {

// RegexParser takes a StringRef as regex and mathes the start of the input
// string against that regex. RegexParser is strictly more powerful than
// StringParser. But I would expect that StringParser is cheaper.
class RegexParser final : public Parser<llvm::StringRef> {
private:
  using StringView = llvm::StringRef;
  std::regex regex;

public:
  using OutputType = StringView;
  using ResultType = typename Parser<StringView>::ResultType;

  RegexParser(StringView r)
      : regex(r.data(), r.size(),
              std::regex_constants::ECMAScript |
                  std::regex_constants::nosubs) {}

  ResultType parse(const InputStream &input) const override {
    const auto view = input.getStringRef();
    std::cmatch res;
    if (std::regex_search(view.begin(), view.end(), res, regex,
                          std::regex_constants::match_continuous)) {
      const auto matchLen = static_cast<size_t>(res.length(0));
      return ResultType(input.consume(matchLen), view.take_front(matchLen));
    }
    return ResultType(input);
  }
};

inline RegexParser regex(const llvm::StringRef &s) { return RegexParser(s); }

} // namespace pcomb

