#include "Utils/Formats/SExpr.h"

#include <cassert>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <stdexcept>
#include <streambuf>
#include <string>
#include <utility>
#include <vector>

using parse_error = std::logic_error;

static inline bool isSpaceChar(int c) {
  return c == ' ' || (c >= '\t' && c <= '\r');
}

static inline bool isEndOfTok(int c) {
  return c == std::char_traits<char>::eof() || isSpaceChar(c) || c == ')' ||
         c == '(';
}

static SExpr parseAtom(std::string &&str) {
  if (!str.empty()) {
    const char first = str[0];
    if ((first >= '0' && first <= '9') || first == '-' || first == '+') {
      const char *begin = str.data();
      const char *end = begin + str.size();
      const char *parseBegin = (first == '+') ? (begin + 1) : begin;
      if (parseBegin < end && (first != '+' || (*parseBegin >= '0' &&
                                                *parseBegin <= '9'))) {
        int val = 0;
        auto res = std::from_chars(parseBegin, end, val, 10);
        if (res.ec == std::errc() && res.ptr == end)
          return SExpr(val);
        if (res.ec == std::errc::result_out_of_range) {
          char *strEnd = nullptr;
          int num = static_cast<int>(std::strtol(str.c_str(), &strEnd, 10));
          if (strEnd == end)
            return SExpr(num);
        }
      }
    }
  }
  return SExpr(std::move(str));
}

std::istream &operator>>(std::istream &is, SExpr &sexp) {
  std::istream::sentry sentry(is, true);
  if (!sentry)
    throw parse_error("Got EOF");

  std::streambuf *sb = is.rdbuf();
  if (!sb)
    throw parse_error("Got EOF");

  constexpr int kEOF = std::char_traits<char>::eof();
  std::vector<std::vector<SExpr>> stack;

  while (true) {
    int c = sb->sgetc();
    while (c != kEOF && isSpaceChar(c)) {
      sb->sbumpc();
      c = sb->sgetc();
    }

    if (c == kEOF) {
      is.setstate(std::ios_base::eofbit);
      throw parse_error("Got EOF");
    }

    if (c == '(') {
      sb->sbumpc();
      stack.emplace_back();
      continue;
    }

    if (c == ')') {
      sb->sbumpc();
      if (stack.empty())
        throw parse_error("Unmatched closing paren");
      std::vector<SExpr> elems = std::move(stack.back());
      stack.pop_back();
      SExpr node(std::move(elems));
      if (stack.empty()) {
        sexp = std::move(node);
        return is;
      }
      stack.back().emplace_back(std::move(node));
      continue;
    }

    std::string str;
    while (!isEndOfTok(c)) {
      str.push_back(static_cast<char>(c));
      sb->sbumpc();
      c = sb->sgetc();
    }

    SExpr node = parseAtom(std::move(str));
    if (stack.empty()) {
      sexp = std::move(node);
      return is;
    }
    stack.back().emplace_back(std::move(node));
  }
}

std::ostream &operator<<(std::ostream &os, const SExpr &sexp) {
  std::ostream::sentry sentry(os);
  if (!sentry)
    return os;

  std::streambuf *sb = os.rdbuf();
  if (!sb)
    return os;

  constexpr int kEOF = std::char_traits<char>::eof();
  auto putChar = [&](char ch) -> bool {
    if (sb->sputc(ch) == kEOF) {
      os.setstate(std::ios_base::badbit);
      return false;
    }
    return true;
  };
  auto putBytes = [&](const char *data, size_t len) -> bool {
    if (len == 0)
      return true;
    if (sb->sputn(data, static_cast<std::streamsize>(len)) !=
        static_cast<std::streamsize>(len)) {
      os.setstate(std::ios_base::badbit);
      return false;
    }
    return true;
  };

  struct Frame {
    const std::vector<SExpr> *elems;
    size_t idx;
  };
  std::vector<Frame> stack;

  const SExpr *cur = &sexp;
  while (true) {
    switch (cur->kind()) {
    case SExpr::TOKEN: {
      const std::string &name = cur->token().name;
      if (!putBytes(name.data(), name.size()))
        return os;
      break;
    }
    case SExpr::INT: {
      char buf[16];
      auto res = std::to_chars(buf, buf + sizeof(buf), cur->num().value);
      if (!putBytes(buf, static_cast<size_t>(res.ptr - buf)))
        return os;
      break;
    }
    case SExpr::LIST: {
      if (!putChar('('))
        return os;
      const auto &elems = cur->list().elems;
      if (!elems.empty()) {
        stack.push_back({&elems, 1});
        cur = &elems[0];
        continue;
      }
      if (!putChar(')'))
        return os;
      break;
    }
    default:
      std::abort();
    }

    while (true) {
      if (stack.empty())
        return os;
      Frame &top = stack.back();
      if (top.idx < top.elems->size()) {
        if (!putChar(' '))
          return os;
        cur = &(*top.elems)[top.idx++];
        break;
      }
      if (!putChar(')'))
        return os;
      stack.pop_back();
    }
  }
}