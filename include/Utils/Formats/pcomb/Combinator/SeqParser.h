#pragma once

#include "Utils/Formats/pcomb/Parser/Parser.h"

#include <tuple>

namespace pcomb {

namespace detail {

// AttrTypeImpl is a (recursive) template to compute the Attribute type of the
// seq parser
template <typename Tuple, size_t I> struct SeqOutputTypeImpl {
private:
  using PrevType = typename SeqOutputTypeImpl<Tuple, I - 1>::type;
  using ParserRefType = std::tuple_element_t<I - 1, Tuple>;
  using ParserType = std::remove_reference_t<ParserRefType>;
  static_assert(std::is_base_of<Parser<typename ParserType::OutputType>,
                                ParserType>::value,
                "SeqParser only accepts parser type");
  using CurrType = typename ParserType::OutputType;

public:
  using type = decltype(std::tuple_cat(std::declval<PrevType>(),
                                       std::declval<std::tuple<CurrType>>()));
};
template <typename Tuple> struct SeqOutputTypeImpl<Tuple, 1> {
private:
  using ParserRefType = std::tuple_element_t<0, Tuple>;
  using ParserType = std::remove_reference_t<ParserRefType>;
  static_assert(std::is_base_of<Parser<typename ParserType::OutputType>,
                                ParserType>::value,
                "SeqParser only accepts parser type");
  using OutputType = typename ParserType::OutputType;

public:
  using type = std::tuple<OutputType>;
};

} // namespace detail

// The SeqParser combinator applies multiple parsers (p0, p1, p2, ...)
// consequtively. If p0 succeeds, it parse the rest of the input string with
// (p1, p2, ...). If one of the parsers fails, the entire combinator fails.
// Otherwise, return the result in a tuple
template <typename... Parsers>
class SeqParser final
    : public Parser<typename detail::SeqOutputTypeImpl<
          std::tuple<Parsers...>, sizeof...(Parsers)>::type> {
public:
  using OutputType =
      typename detail::SeqOutputTypeImpl<std::tuple<Parsers...>,
                                         sizeof...(Parsers)>::type;
  using ResultType = typename Parser<OutputType>::ResultType;

private:
  std::tuple<Parsers...> parsers;

  template <size_t Idx, typename... Acc>
  ResultType parseStep(const InputStream &curInput, Acc &&...acc) const {
    auto curRes = std::get<Idx>(parsers).parse(curInput);
    if (!curRes.success())
      return ResultType(curInput);
    if constexpr (Idx + 1 == sizeof...(Parsers)) {
      return ResultType(std::move(curRes).getInputStream(),
                        OutputType(std::forward<Acc>(acc)...,
                                   std::move(curRes).getOutput()));
    } else {
      auto nextInput = std::move(curRes).getInputStream();
      return parseStep<Idx + 1>(nextInput, std::forward<Acc>(acc)...,
                                std::move(curRes).getOutput());
    }
  }

public:
  SeqParser(Parsers &&...ps) : parsers(std::forward<Parsers>(ps)...) {}

  ResultType parse(const InputStream &input) const override {
    return parseStep<0>(input);
  }
};

template <typename... Parsers> SeqParser<Parsers...> seq(Parsers &&...parsers) {
  return SeqParser<Parsers...>(std::forward<Parsers>(parsers)...);
}

} // namespace pcomb

