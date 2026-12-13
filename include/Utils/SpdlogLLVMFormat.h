#pragma once

#include <spdlog/fmt/fmt.h>

#include <llvm/ADT/SmallString.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/ADT/Twine.h>
#include <llvm/Support/raw_ostream.h>

#include <type_traits>
#include <utility>

#if !defined(SPDLOG_USE_STD_FORMAT)
namespace lotus {
namespace logging {
namespace detail {

template <typename T, typename = void>
struct IsRawOstreamWritable : std::false_type {};

template <typename T>
struct IsRawOstreamWritable<
    T, std::void_t<decltype(std::declval<llvm::raw_ostream &>()
                            << std::declval<const T &>())>> : std::true_type {};

} // namespace detail
} // namespace logging
} // namespace lotus

namespace fmt {

/// Zero-copy formatter for llvm::StringRef (avoids std::string +
/// raw_string_ostream heap allocation on every formatted LLVM name).
template <> struct formatter<llvm::StringRef, char> : formatter<string_view> {
  template <typename FormatContext>
  auto format(const llvm::StringRef &value, FormatContext &ctx) const
      -> decltype(ctx.out()) {
    return formatter<string_view>::format(
        string_view(value.data(), value.size()), ctx);
  }
};

/// Stack-buffered formatter for llvm::Twine.
template <> struct formatter<llvm::Twine, char> : formatter<string_view> {
  template <typename FormatContext>
  auto format(const llvm::Twine &value, FormatContext &ctx) const
      -> decltype(ctx.out()) {
    llvm::SmallString<256> storage;
    const llvm::StringRef ref = value.toStringRef(storage);
    return formatter<string_view>::format(string_view(ref.data(), ref.size()),
                                          ctx);
  }
};

/// Preserve the logging behavior Lotus had with its old bundled fmt: custom
/// LLVM and analysis objects that implement raw_ostream insertion can be used
/// directly in spdlog format arguments.
template <typename T>
struct formatter<
    T, char,
    std::enable_if_t<
        !std::is_same<T, llvm::StringRef>::value &&
        !std::is_same<T, llvm::Twine>::value &&
        !std::is_convertible<const T &, string_view>::value &&
        detail::type_constant<T, char>::value == detail::type::custom_type &&
        lotus::logging::detail::IsRawOstreamWritable<T>::value>>
    : formatter<string_view> {
  template <typename FormatContext>
  auto format(const T &value, FormatContext &ctx) const
      -> decltype(ctx.out()) {
    llvm::SmallString<256> buffer;
    llvm::raw_svector_ostream stream(buffer);
    stream << value;
    return formatter<string_view>::format(
        string_view(buffer.data(), buffer.size()), ctx);
  }
};

} // namespace fmt
#endif
