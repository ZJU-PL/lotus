#pragma once

#include "Utils/Formats/pcomb/Parser/Parser.h"

#include <tuple>

namespace pcomb {

namespace detail {

template <typename Tuple, size_t I> struct AltOutputTypeImpl {
private:
  using PrevType = typename AltOutputTypeImpl<Tuple, I - 1>::type;
  using ParserRefType = std::tuple_element_t<I - 1, Tuple>;
  using ParserType = std::remove_reference_t<ParserRefType>;
  static_assert(std::is_base_of<Parser<typename ParserType::OutputType>,
                                ParserType>::value,
                "AltParser only accepts parser type");
  using CurrType = typename ParserType::OutputType;

public:
  using type = std::common_type_t<PrevType, CurrType>;
};
template <typename Tuple> struct AltOutputTypeImpl<Tuple, 1> {
private:
  using ParserRefType = std::tuple_element_t<0, Tuple>;
  using ParserType = std::remove_reference_t<ParserRefType>;
  static_assert(std::is_base_of<Parser<typename ParserType::OutputType>,
                                ParserType>::value,
                "AltParser only accepts parser type");

public:
  using type = typename ParserType::OutputType;
};

} // namespace detail

// The AltParser combinator applies multiple parser (p0, p1, p2, ...) in turn.
// If p0 succeeds, it returns what p0 returns; otherwise, it tries p1 and return
// what p1 returns if it succeeds; otherwise, try p2, and so on
template <typename... Parsers>
class AltParser final
    : public Parser<typename detail::AltOutputTypeImpl<
          std::tuple<Parsers...>, sizeof...(Parsers)>::type> {
public:
  using OutputType =
      typename detail::AltOutputTypeImpl<std::tuple<Parsers...>,
                                         sizeof...(Parsers)>::type;
  using ResultType = typename Parser<OutputType>::ResultType;

private:
  std::tuple<Parsers...> parsers;

  template <size_t Idx>
  ResultType parseStep(const InputStream &input) const {
    auto res = std::get<Idx>(parsers).parse(input);
    if constexpr (Idx + 1 == sizeof...(Parsers)) {
      if constexpr (std::is_same<decltype(res), ResultType>::value)
        return res;
      else if (res.success())
        return ResultType(std::move(res).getInputStream(),
                          OutputType(std::move(res).getOutput()));
      else
        return ResultType(std::move(res).getInputStream());
    } else {
      if (res.success()) {
        if constexpr (std::is_same<decltype(res), ResultType>::value)
          return res;
        else
          return ResultType(std::move(res).getInputStream(),
                            OutputType(std::move(res).getOutput()));
      }
      return parseStep<Idx + 1>(input);
    }
  }

public:
  AltParser(Parsers &&...ps) : parsers(std::forward<Parsers>(ps)...) {}

  ResultType parse(const InputStream &input) const override {
    return parseStep<0>(input);
  }
};

template <typename... Parsers> AltParser<Parsers...> alt(Parsers &&...parsers) {
  return AltParser<Parsers...>(std::forward<Parsers>(parsers)...);
}

} // namespace pcomb

