/* Copyright (c) 2013 Dropbox, Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "Utils/Formats/json11.hpp"

#include <cassert>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string_view>

namespace json11 {

static const int max_depth = 200;

using std::make_shared;
using std::map;
using std::string;
using std::string_view;
using std::vector;

/* * * * * * * * * * * * * * * * * * * *
 * Serialization
 */

static inline void dump_double(double value, string &out) {
  if (std::isfinite(value)) {
    char buf[32];
    int n = snprintf(buf, sizeof buf, "%.17g", value);
    if (n > 0)
      out.append(buf, static_cast<size_t>(n));
  } else {
    out.append("null", 4);
  }
}

static inline void dump_int(int value, string &out) {
  char buf[16];
  auto res = std::to_chars(buf, buf + sizeof(buf), value);
  out.append(buf, static_cast<size_t>(res.ptr - buf));
}

static inline void dump_bool(bool value, string &out) {
  if (value)
    out.append("true", 4);
  else
    out.append("false", 5);
}

static void dump_string(const string &value, string &out) {
  static constexpr char kHex[] = "0123456789abcdef";
  out.push_back('"');
  const char *data = value.data();
  const size_t len = value.size();
  size_t span_start = 0;

  for (size_t i = 0; i < len; ++i) {
    const unsigned char uch = static_cast<unsigned char>(data[i]);
    const char *esc = nullptr;
    size_t esc_len = 0;
    size_t extra_skip = 0;
    char ubuf[6];

    if (uch == '\\') {
      esc = "\\\\";
      esc_len = 2;
    } else if (uch == '"') {
      esc = "\\\"";
      esc_len = 2;
    } else if (uch <= 0x1f) {
      switch (uch) {
      case '\b':
        esc = "\\b";
        esc_len = 2;
        break;
      case '\f':
        esc = "\\f";
        esc_len = 2;
        break;
      case '\n':
        esc = "\\n";
        esc_len = 2;
        break;
      case '\r':
        esc = "\\r";
        esc_len = 2;
        break;
      case '\t':
        esc = "\\t";
        esc_len = 2;
        break;
      default:
        ubuf[0] = '\\';
        ubuf[1] = 'u';
        ubuf[2] = '0';
        ubuf[3] = '0';
        ubuf[4] = kHex[uch >> 4];
        ubuf[5] = kHex[uch & 0x0f];
        esc = ubuf;
        esc_len = 6;
        break;
      }
    } else if (uch == 0xe2 && i + 2 < len &&
               static_cast<unsigned char>(data[i + 1]) == 0x80) {
      const unsigned char b2 = static_cast<unsigned char>(data[i + 2]);
      if (b2 == 0xa8) {
        esc = "\\u2028";
        esc_len = 6;
        extra_skip = 2;
      } else if (b2 == 0xa9) {
        esc = "\\u2029";
        esc_len = 6;
        extra_skip = 2;
      }
    }

    if (esc != nullptr) {
      if (i > span_start)
        out.append(data + span_start, i - span_start);
      out.append(esc, esc_len);
      i += extra_skip;
      span_start = i + 1;
    }
  }

  if (len > span_start)
    out.append(data + span_start, len - span_start);
  out.push_back('"');
}

static void dump_array(const Json::array &values, string &out) {
  out.push_back('[');
  bool first = true;
  for (const auto &value : values) {
    if (!first)
      out.append(", ", 2);
    value.dump(out);
    first = false;
  }
  out.push_back(']');
}

static void dump_object(const Json::object &values, string &out) {
  out.push_back('{');
  bool first = true;
  for (const auto &kv : values) {
    if (!first)
      out.append(", ", 2);
    dump_string(kv.first, out);
    out.append(": ", 2);
    kv.second.dump(out);
    first = false;
  }
  out.push_back('}');
}

void Json::dump(string &out) const {
  switch (m_value.index()) {
  case 0:
    out.append("null", 4);
    break;
  case 1:
    dump_int(std::get<1>(m_value), out);
    break;
  case 2:
    dump_double(std::get<2>(m_value), out);
    break;
  case 3:
    dump_bool(std::get<3>(m_value), out);
    break;
  case 4:
    dump_string(std::get<4>(m_value), out);
    break;
  case 5:
    dump_array(*std::get<5>(m_value), out);
    break;
  case 6:
    dump_object(*std::get<6>(m_value), out);
    break;
  default:
    break;
  }
}

/* * * * * * * * * * * * * * * * * * * *
 * Static globals - static-init-safe
 */
struct Statics {
  const string empty_string;
  const vector<Json> empty_vector;
  const map<string, Json> empty_map;
  Statics() {}
};

static const Statics &statics() {
  static const Statics s{};
  return s;
}

static const Json &static_null() {
  static const Json json_null;
  return json_null;
}

/* * * * * * * * * * * * * * * * * * * *
 * Constructors
 */

Json::Json(const Json::array &values)
    : m_value(make_shared<const Json::array>(values)) {}
Json::Json(Json::array &&values)
    : m_value(make_shared<const Json::array>(std::move(values))) {}
Json::Json(const Json::object &values)
    : m_value(make_shared<const Json::object>(values)) {}
Json::Json(Json::object &&values)
    : m_value(make_shared<const Json::object>(std::move(values))) {}

/* * * * * * * * * * * * * * * * * * * *
 * Accessors
 */

double Json::number_value() const {
  switch (m_value.index()) {
  case 1:
    return static_cast<double>(std::get<1>(m_value));
  case 2:
    return std::get<2>(m_value);
  default:
    return 0;
  }
}

int Json::int_value() const {
  switch (m_value.index()) {
  case 1:
    return std::get<1>(m_value);
  case 2:
    return static_cast<int>(std::get<2>(m_value));
  default:
    return 0;
  }
}

bool Json::bool_value() const {
  if (m_value.index() == 3)
    return std::get<3>(m_value);
  return false;
}

const string &Json::string_value() const {
  if (m_value.index() == 4)
    return std::get<4>(m_value);
  return statics().empty_string;
}

const vector<Json> &Json::array_items() const {
  if (m_value.index() == 5)
    return *std::get<5>(m_value);
  return statics().empty_vector;
}

const map<string, Json> &Json::object_items() const {
  if (m_value.index() == 6)
    return *std::get<6>(m_value);
  return statics().empty_map;
}

const Json &Json::operator[](size_t i) const {
  if (m_value.index() == 5) {
    const auto &items = *std::get<5>(m_value);
    if (i < items.size())
      return items[i];
  }
  return static_null();
}

const Json &Json::operator[](const string &key) const {
  if (m_value.index() == 6) {
    const auto &items = *std::get<6>(m_value);
    auto iter = items.find(key);
    if (iter != items.end())
      return iter->second;
  }
  return static_null();
}

/* * * * * * * * * * * * * * * * * * * *
 * Comparison
 */

bool Json::operator==(const Json &other) const {
  const size_t idx = m_value.index();
  const size_t oidx = other.m_value.index();
  if (idx == oidx) {
    switch (idx) {
    case 0:
      return true;
    case 1:
      return std::get<1>(m_value) == std::get<1>(other.m_value);
    case 2:
      return std::get<2>(m_value) == std::get<2>(other.m_value);
    case 3:
      return std::get<3>(m_value) == std::get<3>(other.m_value);
    case 4:
      return std::get<4>(m_value) == std::get<4>(other.m_value);
    case 5: {
      const auto &a = std::get<5>(m_value);
      const auto &b = std::get<5>(other.m_value);
      return a == b || *a == *b;
    }
    case 6: {
      const auto &a = std::get<6>(m_value);
      const auto &b = std::get<6>(other.m_value);
      return a == b || *a == *b;
    }
    default:
      return false;
    }
  }
  if ((idx == 1 && oidx == 2) || (idx == 2 && oidx == 1))
    return number_value() == other.number_value();
  return false;
}

bool Json::operator<(const Json &other) const {
  const Type t1 = type();
  const Type t2 = other.type();
  if (t1 != t2)
    return t1 < t2;
  const size_t idx = m_value.index();
  if (idx == other.m_value.index()) {
    switch (idx) {
    case 0:
      return false;
    case 1:
      return std::get<1>(m_value) < std::get<1>(other.m_value);
    case 2:
      return std::get<2>(m_value) < std::get<2>(other.m_value);
    case 3:
      return std::get<3>(m_value) < std::get<3>(other.m_value);
    case 4:
      return std::get<4>(m_value) < std::get<4>(other.m_value);
    case 5: {
      const auto &a = std::get<5>(m_value);
      const auto &b = std::get<5>(other.m_value);
      return a != b && *a < *b;
    }
    case 6: {
      const auto &a = std::get<6>(m_value);
      const auto &b = std::get<6>(other.m_value);
      return a != b && *a < *b;
    }
    default:
      return false;
    }
  }
  return number_value() < other.number_value();
}

/* * * * * * * * * * * * * * * * * * * *
 * Parsing
 */

static inline string esc(char c) {
  char buf[12];
  if (static_cast<uint8_t>(c) >= 0x20 && static_cast<uint8_t>(c) <= 0x7f) {
    snprintf(buf, sizeof buf, "'%c' (%d)", c, c);
  } else {
    snprintf(buf, sizeof buf, "(%d)", c);
  }
  return string(buf);
}

static inline bool in_range(long x, long lower, long upper) {
  return (x >= lower && x <= upper);
}

static inline int hex_nibble(char c) {
  if (c >= '0' && c <= '9')
    return c - '0';
  if (c >= 'a' && c <= 'f')
    return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F')
    return 10 + (c - 'A');
  return -1;
}

namespace {
struct JsonParser final {
  string_view str;
  size_t i;
  string &err;
  bool failed;
  const JsonParse strategy;

  Json fail(string &&msg) { return fail(std::move(msg), Json()); }

  template <typename T> T fail(string &&msg, const T err_ret) {
    if (!failed)
      err = std::move(msg);
    failed = true;
    return err_ret;
  }

  void consume_whitespace() {
    const char *data = str.data();
    const size_t n = str.size();
    while (i < n) {
      const char c = data[i];
      if (c == ' ' || c == '\r' || c == '\n' || c == '\t')
        ++i;
      else
        break;
    }
  }

  bool consume_comment() {
    const char *data = str.data();
    const size_t n = str.size();
    if (i >= n || data[i] != '/')
      return false;

    ++i;
    if (i == n)
      return fail("unexpected end of input after start of comment", false);

    if (data[i] == '/') {
      ++i;
      while (i < n && data[i] != '\n')
        ++i;
      return true;
    }

    if (data[i] == '*') {
      ++i;
      if (i + 2 > n)
        return fail("unexpected end of input inside multi-line comment", false);
      while (!(data[i] == '*' && data[i + 1] == '/')) {
        ++i;
        if (i + 2 > n)
          return fail("unexpected end of input inside multi-line comment",
                      false);
      }
      i += 2;
      return true;
    }

    return fail("malformed comment", false);
  }

  void consume_garbage() {
    consume_whitespace();
    if (strategy == JsonParse::COMMENTS) {
      bool comment_found = false;
      do {
        comment_found = consume_comment();
        if (failed)
          return;
        consume_whitespace();
      } while (comment_found);
    }
  }

  char get_next_token() {
    consume_garbage();
    if (failed)
      return static_cast<char>(0);
    if (i == str.size())
      return fail("unexpected end of input", static_cast<char>(0));

    return str[i++];
  }

  void encode_utf8(long pt, string &out) {
    if (pt < 0)
      return;

    if (pt < 0x80) {
      out.push_back(static_cast<char>(pt));
    } else if (pt < 0x800) {
      char buf[2] = {static_cast<char>((pt >> 6) | 0xC0),
                     static_cast<char>((pt & 0x3F) | 0x80)};
      out.append(buf, 2);
    } else if (pt < 0x10000) {
      char buf[3] = {static_cast<char>((pt >> 12) | 0xE0),
                     static_cast<char>(((pt >> 6) & 0x3F) | 0x80),
                     static_cast<char>((pt & 0x3F) | 0x80)};
      out.append(buf, 3);
    } else {
      char buf[4] = {static_cast<char>((pt >> 18) | 0xF0),
                     static_cast<char>(((pt >> 12) & 0x3F) | 0x80),
                     static_cast<char>(((pt >> 6) & 0x3F) | 0x80),
                     static_cast<char>((pt & 0x3F) | 0x80)};
      out.append(buf, 4);
    }
  }

  string parse_string() {
    const char *data = str.data();
    const size_t n = str.size();
    const size_t fast_start = i;

    // Fast path: unescaped string (the overwhelmingly common case).
    while (i < n) {
      const unsigned char c = static_cast<unsigned char>(data[i]);
      if (c == '"') {
        const size_t len = i - fast_start;
        ++i;
        return string(data + fast_start, len);
      }
      if (c == '\\' || c <= 0x1f)
        break;
      ++i;
    }

    string out;
    if (i > fast_start)
      out.assign(data + fast_start, i - fast_start);
    long last_escaped_codepoint = -1;

    while (true) {
      if (i == n)
        return fail("unexpected end of input in string", string());

      const size_t span_start = i;
      while (i < n) {
        const unsigned char c = static_cast<unsigned char>(data[i]);
        if (c == '"' || c == '\\' || c <= 0x1f)
          break;
        ++i;
      }

      if (i > span_start) {
        if (last_escaped_codepoint >= 0) {
          encode_utf8(last_escaped_codepoint, out);
          last_escaped_codepoint = -1;
        }
        out.append(data + span_start, i - span_start);
      }

      if (i == n)
        return fail("unexpected end of input in string", string());

      char ch = data[i++];

      if (ch == '"') {
        encode_utf8(last_escaped_codepoint, out);
        return out;
      }

      if (static_cast<unsigned char>(ch) <= 0x1f)
        return fail("unescaped " + esc(ch) + " in string", string());

      // Handle escapes (ch == '\\').
      if (i == n)
        return fail("unexpected end of input in string", string());

      ch = data[i++];

      if (ch == 'u') {
        if (i + 4 > n)
          return fail("bad \\u escape: " + string(str.substr(i)), string());

        long codepoint = 0;
        for (size_t j = 0; j < 4; ++j) {
          int nib = hex_nibble(data[i + j]);
          if (nib < 0)
            return fail("bad \\u escape: " + string(data + i, 4), string());
          codepoint = (codepoint << 4) | nib;
        }

        if (in_range(last_escaped_codepoint, 0xD800, 0xDBFF) &&
            in_range(codepoint, 0xDC00, 0xDFFF)) {
          encode_utf8((((last_escaped_codepoint - 0xD800) << 10) |
                       (codepoint - 0xDC00)) +
                          0x10000,
                      out);
          last_escaped_codepoint = -1;
        } else {
          encode_utf8(last_escaped_codepoint, out);
          last_escaped_codepoint = codepoint;
        }

        i += 4;
        continue;
      }

      encode_utf8(last_escaped_codepoint, out);
      last_escaped_codepoint = -1;

      if (ch == 'b') {
        out.push_back('\b');
      } else if (ch == 'f') {
        out.push_back('\f');
      } else if (ch == 'n') {
        out.push_back('\n');
      } else if (ch == 'r') {
        out.push_back('\r');
      } else if (ch == 't') {
        out.push_back('\t');
      } else if (ch == '"' || ch == '\\' || ch == '/') {
        out.push_back(ch);
      } else {
        return fail("invalid escape character " + esc(ch), string());
      }
    }
  }

  Json parse_number() {
    const char *data = str.data();
    const size_t n = str.size();
    const size_t start_pos = i;
    bool neg = false;

    if (i < n && data[i] == '-') {
      neg = true;
      ++i;
    }

    int64_t int_acc = 0;
    constexpr size_t kMaxIntChars =
        static_cast<size_t>(std::numeric_limits<int>::digits10);

    // Integer part
    if (i < n && data[i] == '0') {
      ++i;
      if (i < n && data[i] >= '0' && data[i] <= '9')
        return fail("leading 0s not permitted in numbers");
    } else if (i < n && data[i] >= '1' && data[i] <= '9') {
      int_acc = data[i] - '0';
      ++i;
      while (i < n && data[i] >= '0' && data[i] <= '9') {
        if ((i - start_pos) < kMaxIntChars)
          int_acc = int_acc * 10 + (data[i] - '0');
        ++i;
      }
    } else {
      const char bad = (i < n) ? data[i] : '\0';
      return fail("invalid " + esc(bad) + " in number");
    }

    if ((i == n || (data[i] != '.' && data[i] != 'e' && data[i] != 'E')) &&
        (i - start_pos) <= kMaxIntChars) {
      return Json(static_cast<int>(neg ? -int_acc : int_acc));
    }

    // Decimal part
    if (i < n && data[i] == '.') {
      ++i;
      if (i == n || data[i] < '0' || data[i] > '9')
        return fail("at least one digit required in fractional part");

      while (i < n && data[i] >= '0' && data[i] <= '9')
        ++i;
    }

    // Exponent part
    if (i < n && (data[i] == 'e' || data[i] == 'E')) {
      ++i;
      if (i < n && (data[i] == '+' || data[i] == '-'))
        ++i;

      if (i == n || data[i] < '0' || data[i] > '9')
        return fail("at least one digit required in exponent");

      while (i < n && data[i] >= '0' && data[i] <= '9')
        ++i;
    }

    const size_t num_len = i - start_pos;
    if (num_len < 64) {
      char buf[64];
      std::memcpy(buf, data + start_pos, num_len);
      buf[num_len] = '\0';
      return Json(std::strtod(buf, nullptr));
    }
    string tmp(data + start_pos, num_len);
    return Json(std::strtod(tmp.c_str(), nullptr));
  }

  Json expect(string_view expected, Json res) {
    assert(i != 0);
    --i;
    if (str.size() - i >= expected.size() &&
        std::memcmp(str.data() + i, expected.data(), expected.size()) == 0) {
      i += expected.size();
      return res;
    }
    return fail("parse error: expected " + string(expected) + ", got " +
                string(str.substr(i, expected.size())));
  }

  Json parse_json(int depth) {
    if (depth > max_depth)
      return fail("exceeded maximum nesting depth");

    char ch = get_next_token();
    if (failed)
      return Json();

    if (ch == '-' || (ch >= '0' && ch <= '9')) {
      --i;
      return parse_number();
    }

    if (ch == 't')
      return expect("true", true);

    if (ch == 'f')
      return expect("false", false);

    if (ch == 'n')
      return expect("null", Json());

    if (ch == '"')
      return Json(parse_string());

    if (ch == '{') {
      map<string, Json> data;
      ch = get_next_token();
      if (ch == '}')
        return Json(std::move(data));

      while (true) {
        if (ch != '"')
          return fail("expected '\"' in object, got " + esc(ch));

        string key = parse_string();
        if (failed)
          return Json();

        ch = get_next_token();
        if (ch != ':')
          return fail("expected ':' in object, got " + esc(ch));

        Json val = parse_json(depth + 1);
        if (failed)
          return Json();
        data.insert_or_assign(std::move(key), std::move(val));

        ch = get_next_token();
        if (ch == '}')
          break;
        if (ch != ',')
          return fail("expected ',' in object, got " + esc(ch));

        ch = get_next_token();
      }
      return Json(std::move(data));
    }

    if (ch == '[') {
      vector<Json> data;
      ch = get_next_token();
      if (ch == ']')
        return Json(std::move(data));

      while (true) {
        --i;
        Json elem = parse_json(depth + 1);
        if (failed)
          return Json();
        data.push_back(std::move(elem));

        ch = get_next_token();
        if (ch == ']')
          break;
        if (ch != ',')
          return fail("expected ',' in list, got " + esc(ch));

        ch = get_next_token();
        (void)ch;
      }
      return Json(std::move(data));
    }

    return fail("expected value, got " + esc(ch));
  }
};

static Json parse_view(string_view in, string &err, JsonParse strategy) {
  JsonParser parser{in, 0, err, false, strategy};
  Json result = parser.parse_json(0);

  // Check for any trailing garbage
  parser.consume_garbage();
  if (parser.failed)
    return Json();
  if (parser.i != in.size())
    return parser.fail("unexpected trailing " + esc(in[parser.i]));

  return result;
}
} // namespace

Json Json::parse(const string &in, string &err, JsonParse strategy) {
  return parse_view(in, err, strategy);
}

Json Json::parse(const char *in, string &err, JsonParse strategy) {
  if (in)
    return parse_view(string_view(in), err, strategy);
  err = "null input";
  return nullptr;
}

// Documented in json11.hpp
vector<Json> Json::parse_multi(const string &in,
                               std::string::size_type &parser_stop_pos,
                               string &err, JsonParse strategy) {
  JsonParser parser{in, 0, err, false, strategy};
  parser_stop_pos = 0;
  vector<Json> json_vec;
  while (parser.i != in.size() && !parser.failed) {
    json_vec.push_back(parser.parse_json(0));
    if (parser.failed)
      break;

    // Check for another object
    parser.consume_garbage();
    if (parser.failed)
      break;
    parser_stop_pos = parser.i;
  }
  return json_vec;
}

/* * * * * * * * * * * * * * * * * * * *
 * Shape-checking
 */

bool Json::has_shape(const shape &types, string &err) const {
  if (!is_object()) {
    err = "expected JSON object, got " + dump();
    return false;
  }

  for (auto &item : types) {
    if ((*this)[item.first].type() != item.second) {
      err = "bad type for " + item.first + " in " + dump();
      return false;
    }
  }

  return true;
}

} // namespace json11
