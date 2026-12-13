#pragma once

#include <cassert>

#include <llvm/ADT/StringRef.h>

namespace pcomb {

class InputStream {
private:
  struct Position {
    size_t row, col;
  };

  llvm::StringRef str;
  Position pos;

  InputStream(const llvm::StringRef &s, const Position &p) : str(s), pos(p) {}

public:
  InputStream(llvm::StringRef s) : str(s), pos({1, 1}) {}

  bool isEOF() const { return str.empty(); }

  const char *getRawBuffer() const { return str.data(); }
  llvm::StringRef getStringRef() const { return str; }
  size_t size() const { return str.size(); }

  InputStream consume(size_t n) const {
    assert(n <= str.size());
    if (n == 0)
      return *this;
    auto newPos = pos;
    const char *data = str.data();
    for (size_t i = 0; i < n; ++i) {
      if (data[i] == '\n') {
        ++newPos.row;
        newPos.col = 1;
      } else {
        ++newPos.col;
      }
    }
    return InputStream(str.drop_front(n), newPos);
  }

  size_t getLineNumber() const { return pos.row; }
  size_t getColumnNumber() const { return pos.col; }
};

} // namespace pcomb

