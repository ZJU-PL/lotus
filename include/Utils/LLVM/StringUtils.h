/**
 * \file StringUtils.h
 * \brief String manipulation and formatting utilities
 * \author Lotus Team
 *
 * This file provides various string utilities including:
 * - Safe formatting functions (similar to sprintf)
 * - String escaping for HTML/markdown
 * - Text alignment and output utilities
 * - Ordinal suffix generation
 */
#pragma once

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

#include <llvm/ADT/StringRef.h>
#include <llvm/Support/raw_ostream.h>

using namespace llvm;

// An immediate-to-use string formatting function
template <typename... Args>
std::string format_str(const char *format, Args... args) {
  // First try a small stack buffer and construct using the known length.
  constexpr int BUF_SIZE = 256;
  char stack_buf[BUF_SIZE];
  const int written = std::snprintf(stack_buf, BUF_SIZE, format, args...);
  if (written < 0)
    return {};
  const std::size_t len = static_cast<std::size_t>(written);
  if (len < static_cast<std::size_t>(BUF_SIZE))
    return std::string(stack_buf, len);

  // Format directly into a single appropriately sized std::string.
  std::string out(len, '\0');
  std::snprintf(out.data(), len + 1, format, args...);
  return out;
}

// Store the formatted string into a string
template <typename... Args>
void format_str(std::string &res_str, const char *format, Args... args) {
  constexpr int BUF_SIZE = 256;
  char stack_buf[BUF_SIZE];
  const int written = std::snprintf(stack_buf, BUF_SIZE, format, args...);
  if (written < 0) {
    res_str.clear();
    return;
  }
  const std::size_t len = static_cast<std::size_t>(written);
  if (len < static_cast<std::size_t>(BUF_SIZE)) {
    res_str.assign(stack_buf, len);
  } else {
    res_str.resize(len);
    std::snprintf(res_str.data(), len + 1, format, args...);
  }
}

// The string is allocated with customized allocator
// Please include Allocator.h to use this function, otherwise it gets compile
// error
template <class Allocator, typename... Args>
StringRef hooked_format_str(Allocator &A, const char *fmt, Args... args) {
  constexpr int BUF_SIZE = 256;
  char stack_buf[BUF_SIZE];
  const int written = std::snprintf(stack_buf, BUF_SIZE, fmt, args...);
  if (written < 0)
    return StringRef();
  const std::size_t len = static_cast<std::size_t>(written);
  const std::size_t size = len + 1;
  char *buffer = A.template Allocate<char>(size);

  if (size <= static_cast<std::size_t>(BUF_SIZE)) {
    std::memcpy(buffer, stack_buf, size);
  } else {
    std::snprintf(buffer, size, fmt, args...);
  }

  return StringRef(buffer, len);
}

// Copy the input string into a char array
// Please include Allocator.h to use this function, otherwise it gets compile
// error
template <class Allocator>
StringRef copy_string(const std::string &str, Allocator &A) {
  const std::size_t size = str.size();
  char *new_str = A.template Allocate<char>(size + 1);
  if (size > 0)
    std::memcpy(new_str, str.data(), size);
  new_str[size] = '\0';
  return StringRef(new_str, size);
}

// Escape the meta-characters in the string
std::string html_escape_string(const std::string &);

// Construct a markdown style emphasis of given string
inline std::string emph_str(const std::string &str) {
  std::string out;
  out.reserve(str.size() + 7);
  out.append("<b>", 3);
  out.append(str);
  out.append("</b>", 4);
  return out;
}

// A markdown style italic
inline std::string italic_str(const std::string &str) {
  std::string out;
  out.reserve(str.size() + 7);
  out.append("<i>", 3);
  out.append(str);
  out.append("</i>", 4);
  return out;
}

inline std::string color_str(const std::string &str, const std::string &color) {
  std::string out;
  out.reserve(str.size() + color.size() + 20);
  out.append("<font color=", 12);
  out.append(color);
  out.push_back('>');
  out.append(str);
  out.append("</font>", 7);
  return out;
}

// Remove the string \p prefix from the prefix of string \p str
// Return true if something is removed
bool remove_prefix(StringRef &str, StringRef prefix);

// Draw a separate line with character \p sep at length \p l to the stream O
// If \p end_line is true, a \n will be placed at the end
void draw_separate_line(raw_ostream &O, int l, char sep = '-',
                        bool end_line = true);

/*
 * Following three functions output a middle, left, and right aligned string \p
 * text. The string is padded to length \p l with char \p padc. End the line if
 * \p end_line is true
 */
void output_padded_text(raw_ostream &O, StringRef text, int l, char padc = ' ',
                        bool end_line = true);
void output_left_aligned_text(raw_ostream &O, StringRef text, int l,
                              char padc = ' ', bool end_line = true);
void output_right_aligned_text(raw_ostream &O, StringRef text, int l,
                               char padc = ' ', bool end_line = true);

// Returns either "st", "nd", "rd" or "th" depending on the number.
// e.g. int t = 21; printf("%d%s", t, ordinalSuffix(t));
// will print: "21st"
const char *ordinal_suffix(int n);

// a lazyman helper function.
std::string ordinal_string(int n);

// return the binary string of the parameter
std::string to_binary_string(int n);

// Bool to string
inline const char *bool_to_string(bool b) { return b ? "true" : "false"; }
