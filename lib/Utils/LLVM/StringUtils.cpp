#include "Utils/LLVM/StringUtils.h"

#include <charconv>

using namespace std;

// Removes the given prefix from the string if present. Returns true if removed.
bool remove_prefix(StringRef &str, StringRef prefix) {
  if (str.startswith(prefix)) {
    str = str.drop_front(prefix.size());
    return true;
  }

  return false;
}

// Draws a line of the given length using the specified character.
static void draw_line_with(raw_ostream &O, int length, char sym) {
  if (length <= 0)
    return;
  constexpr int BUF_SIZE = 64;
  char buf[BUF_SIZE];
  std::memset(buf, sym, BUF_SIZE);

  int times = length / BUF_SIZE;
  int remainder = length - BUF_SIZE * times;

  for (; times > 0; --times)
    O.write(buf, BUF_SIZE);

  if (remainder > 0)
    O.write(buf, static_cast<size_t>(remainder));
}

// Draws a separator line with optional newline.
void draw_separate_line(raw_ostream &O, int length, char sep, bool end_line) {
  draw_line_with(O, length, sep);
  if (end_line)
    O << "\n";
}

// Outputs text centered with padding characters.
void output_padded_text(raw_ostream &O, StringRef text, int l, char padc,
                        bool end_line) {
  int padding_size = l - text.size();
  if (padding_size <= 0) {
    O << text << "\n";
    return;
  }

  draw_line_with(O, padding_size / 2, padc);
  O << text;
  draw_line_with(O, (padding_size + 1) / 2, padc);
  if (end_line)
    O << "\n";
}

// Outputs text left-aligned with padding.
void output_left_aligned_text(raw_ostream &O, StringRef text, int l, char padc,
                              bool end_line) {
  O << text;
  int padding_size = l - text.size();
  if (padding_size > 0)
    draw_line_with(O, padding_size, padc);
  if (end_line)
    O << "\n";
}

// Outputs text right-aligned with padding.
void output_right_aligned_text(raw_ostream &O, StringRef text, int l, char padc,
                               bool end_line) {
  int padding_size = l - text.size();
  if (padding_size > 0)
    draw_line_with(O, padding_size, padc);
  O << text;
  if (end_line)
    O << "\n";
}

// Returns the ordinal suffix (st, nd, rd, th) for a number.
const char *ordinal_suffix(int n) {
  // make n always positive. This is faster than having to check for
  // negative cases.
  n = n < 0 ? -n : n; // same as n = abs(n); but faster, so there.

  // Numbers from 11 to 13 don't have st, nd, rd
  if (10 < n && n < 14)
    return "th";

  switch (n % 10) {
  case 1:
    return "st";

  case 2:
    return "nd";

  case 3:
    return "rd";

  default:
    return "th";
  }
}

// Returns a number with its ordinal suffix as a string.
std::string ordinal_string(int n) {
  char buf[24];
  auto [ptr, ec] = std::to_chars(buf, buf + 16, n);
  const char *suffix = ordinal_suffix(n);
  ptr[0] = suffix[0];
  ptr[1] = suffix[1];
  return std::string(buf, static_cast<size_t>((ptr - buf) + 2));
}

// Converts an integer to its binary string representation.
std::string to_binary_string(int n) {
  char buf[64];
  char *p = buf + sizeof(buf);
  while (n != 0) {
    *--p = (n % 2 == 0) ? '0' : '1';
    n /= 2;
  }
  return std::string(p, buf + sizeof(buf));
}

// Escapes special characters in a string for HTML output.
string html_escape_string(const string &data) {
  size_t pos = data.find_first_of(" &\"'<>");
  if (pos == std::string::npos)
    return data;

  std::string buffer;
  buffer.reserve(data.size() + (data.size() >> 1));
  size_t last = 0;
  const size_t len = data.size();

  while (pos != std::string::npos) {
    if (pos > last)
      buffer.append(data.data() + last, pos - last);
    switch (data[pos]) {
    case ' ':
      buffer.append("&nbsp;", 6);
      break;
    case '&':
      buffer.append("&amp;", 5);
      break;
    case '\"':
      buffer.append("&quot;", 6);
      break;
    case '\'':
      buffer.append("&#39;", 5);
      break;
    case '<':
      buffer.append("&lt;", 4);
      break;
    case '>':
      buffer.append("&gt;", 4);
      break;
    default:
      buffer.push_back(data[pos]);
      break;
    }
    last = pos + 1;
    pos = data.find_first_of(" &\"'<>", last);
  }

  if (last < len)
    buffer.append(data.data() + last, len - last);

  return buffer;
}