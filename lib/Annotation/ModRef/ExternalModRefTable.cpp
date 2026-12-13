#include "Annotation/ModRef/ExternalModRefTable.h"

#include "Utils/LLVM/IO/ReadFile.h"

#include <llvm/ADT/StringRef.h>
#include <llvm/Support/raw_ostream.h>

using namespace llvm;

namespace annotation {

namespace {
inline bool isTableWS(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' ||
         c == '\r';
}

inline bool isIdChar(unsigned char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_' || c == '.';
}

inline void skipWS(StringRef s, size_t &pos) {
  const size_t n = s.size();
  while (pos < n && isTableWS(s[pos]))
    ++pos;
}

inline StringRef parseId(StringRef s, size_t &pos) {
  const size_t start = pos;
  const size_t n = s.size();
  while (pos < n && isIdChar(static_cast<unsigned char>(s[pos])))
    ++pos;
  return s.slice(start, pos);
}

inline bool consumeLiteral(StringRef s, size_t &pos, StringRef lit) {
  if (s.drop_front(pos).startswith(lit)) {
    pos += lit.size();
    return true;
  }
  return false;
}

inline bool parseIdx(StringRef s, size_t &pos, bool &ok, uint8_t &out) {
  const size_t n = s.size();
  if (pos >= n || s[pos] < '0' || s[pos] > '9')
    return false;
  uint64_t num = 0;
  bool overflow = false;
  while (pos < n && s[pos] >= '0' && s[pos] <= '9') {
    if (!overflow) {
      num = num * 10 + static_cast<uint64_t>(s[pos] - '0');
      if (num > 255)
        overflow = true;
    }
    ++pos;
  }
  if (overflow || num > 255) {
    llvm::errs() << "[ExternalModRefTable] Error: argument index " << num
                 << " exceeds maximum of 255\n";
    ok = false;
    out = 0;
    return true;
  }
  out = static_cast<uint8_t>(num);
  return true;
}

inline bool parsePos(StringRef s, size_t &pos, bool &ok, APosition &out) {
  if (consumeLiteral(s, pos, "Ret")) {
    out = APosition::getReturnPosition();
    return true;
  }
  if (consumeLiteral(s, pos, "Arg")) {
    uint8_t argIdx = 0;
    if (!parseIdx(s, pos, ok, argIdx))
      return false;
    out = APosition::getArgPosition(argIdx);
    return true;
  }
  if (consumeLiteral(s, pos, "AfterArg")) {
    uint8_t argIdx = 0;
    if (!parseIdx(s, pos, ok, argIdx))
      return false;
    out = APosition::getAfterArgPosition(argIdx);
    return true;
  }
  return false;
}

inline void getLineAndColumn(StringRef s, size_t pos, size_t &line,
                             size_t &col) {
  line = 1;
  size_t lineStart = 0;
  const size_t limit = pos < s.size() ? pos : s.size();
  for (size_t i = 0; i < limit; ++i) {
    if (s[i] == '\n') {
      ++line;
      lineStart = i + 1;
    }
  }
  col = (limit - lineStart) + 1;
}
} // namespace

/**
 * Internal helper that builds the table and reports success via the ok
 * out-parameter.  Declared as a static member so it can access the private
 * `table` field.  Uses an out-parameter instead of a structured binding to
 * remain compatible with C++14.
 */
ExternalModRefTable
ExternalModRefTable::buildTableImpl(const StringRef &fileContent, bool &ok) {
  ExternalModRefTable table;
  ok = true;

  const size_t n = fileContent.size();
  size_t pos = 0;
  bool parseError = false;
  size_t errorPos = 0;

  while (true) {
    const size_t entryStart = pos;
    skipWS(fileContent, pos);
    if (pos >= n)
      break;

    // Comment: '#' up to (not including) newline
    if (fileContent[pos] == '#') {
      ++pos;
      while (pos < n && fileContent[pos] != '\n')
        ++pos;
      continue;
    }

    // Prefix IGNORE <id>
    if (fileContent.drop_front(pos).startswith("IGNORE")) {
      size_t tmp = pos + 6;
      skipWS(fileContent, tmp);
      StringRef ignoredName = parseId(fileContent, tmp);
      if (!ignoredName.empty()) {
        pos = tmp;
        auto res = table.table.try_emplace(ignoredName);
        if (!res.second) {
          llvm::errs() << "[ExternalModRefTable] Warning: duplicate entry for '"
                       << ignoredName << "' — second IGNORE ignored\n";
        }
        continue;
      }
    }

    // <id> ...
    StringRef name = parseId(fileContent, pos);
    if (name.empty()) {
      parseError = true;
      errorPos = entryStart;
      break;
    }

    skipWS(fileContent, pos);

    // Postfix <id> IGNORE
    if (consumeLiteral(fileContent, pos, "IGNORE")) {
      table.table.try_emplace(name);
      continue;
    }

    // Regular entry: <id> (MOD|REF) <mpos> (D|R)
    ModRefType mtype;
    if (consumeLiteral(fileContent, pos, "MOD")) {
      mtype = ModRefType::Mod;
    } else if (consumeLiteral(fileContent, pos, "REF")) {
      mtype = ModRefType::Ref;
    } else {
      parseError = true;
      errorPos = entryStart;
      break;
    }

    skipWS(fileContent, pos);
    APosition mpos = APosition::getReturnPosition();
    if (!parsePos(fileContent, pos, ok, mpos)) {
      parseError = true;
      errorPos = entryStart;
      break;
    }

    skipWS(fileContent, pos);
    if (pos >= n) {
      parseError = true;
      errorPos = entryStart;
      break;
    }

    ModRefClass mclass;
    if (fileContent[pos] == 'D') {
      mclass = ModRefClass::DirectMemory;
      ++pos;
    } else if (fileContent[pos] == 'R') {
      mclass = ModRefClass::ReachableMemory;
      ++pos;
    } else {
      parseError = true;
      errorPos = entryStart;
      break;
    }

    table.table[name].addEffect(ModRefEffect(mtype, mclass, mpos));
  }

  if (parseError || !fileContent.drop_front(pos).ltrim().empty()) {
    size_t line = 1, col = 1;
    getLineAndColumn(fileContent, parseError ? errorPos : pos, line, col);
    llvm::errs() << "[ExternalModRefTable] Error: parsing mod/ref config file "
                    "failed at line "
                 << line << ", column " << col << "\n";
    ok = false;
  }

  return table;
}

/**
 * Builds a mod/ref effect table from a configuration file's content.
 * Aborts the process on parse error (preserves the original public API).
 */
ExternalModRefTable
ExternalModRefTable::buildTable(const StringRef &fileContent) {
  bool ok = false;
  ExternalModRefTable tbl = buildTableImpl(fileContent, ok);
  if (!ok)
    std::exit(-1);
  return tbl;
}

/**
 * Loads an external mod/ref table from a file.
 *
 * @param fileName The path to the configuration file
 * @return A fully populated ExternalModRefTable
 */
ExternalModRefTable ExternalModRefTable::loadFromFile(const char *fileName) {
  auto memBuf = util::io::readFileIntoBuffer(fileName);
  return buildTable(memBuf->getBuffer());
}

/**
 * Loads an external mod/ref table from a file without calling std::exit().
 * Returns false (and reports the error via llvm::errs()) on parse failure,
 * giving the caller a chance to recover.
 *
 * @param fileName  The path to the configuration file
 * @param outTable  Populated on success
 * @return true on success, false on parse error
 */
bool ExternalModRefTable::loadFromFile(const char *fileName,
                                       ExternalModRefTable &outTable) {
  auto memBuf = util::io::readFileIntoBuffer(fileName);
  bool ok = false;
  ExternalModRefTable tbl = buildTableImpl(memBuf->getBuffer(), ok);
  if (ok)
    outTable = std::move(tbl);
  return ok;
}

} // namespace annotation
