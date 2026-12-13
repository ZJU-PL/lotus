#pragma once

#include "Utils/Formats/pcomb/Parser/Parser.h"

#include <type_traits>

namespace pcomb {

// The ParserAdapter combinator takes another parser p0, fails if p0 fails, and
// convert p0's result to T using the function specified by the user if
// succeeds.
template <typename Converter, typename ParserA>
class ParserAdapter final
    : public Parser<
          std::invoke_result_t<Converter, typename ParserA::OutputType>> {
private:
  ParserA pa;
  Converter conv;

  using AdapterInputType = typename ParserA::OutputType;
  using AdapterOutputType = std::invoke_result_t<Converter, AdapterInputType>;

public:
  using OutputType = AdapterOutputType;
  using ResultType = typename Parser<OutputType>::ResultType;

  template <typename PA, typename C>
  ParserAdapter(PA &&p, C &&c)
      : pa(std::forward<PA>(p)), conv(std::forward<C>(c)) {}

  ResultType parse(const InputStream &input) const override {
    auto pResult = pa.parse(input);
    if (pResult.success())
      return ResultType(std::move(pResult).getInputStream(),
                        conv(std::move(pResult).getOutput()));
    return ResultType(std::move(pResult).getInputStream());
  }
};

template <typename Converter, typename ParserA>
auto rule(ParserA &&p, Converter &&c) {
  using ParserType = std::remove_reference_t<ParserA>;
  return ParserAdapter<Converter, ParserType>(std::forward<ParserA>(p),
                                              std::forward<Converter>(c));
}

} // namespace pcomb

