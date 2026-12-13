#include "Annotation/Pointer/ExternalPointerTable.h"

#include "Utils/LLVM/IO/ReadFile.h"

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
    llvm::errs() << "[ExternalPointerTable] Error: argument index " << num
                 << " exceeds maximum of 255\n";
    ok = false;
    out = 0;
    return true;
  }
  out = static_cast<uint8_t>(num);
  return true;
}

inline bool parseArgPos(StringRef s, size_t &pos, bool &ok, APosition &out) {
  if (!consumeLiteral(s, pos, "Arg"))
    return false;
  uint8_t argIdx = 0;
  if (!parseIdx(s, pos, ok, argIdx))
    return false;
  out = APosition::getArgPosition(argIdx);
  return true;
}

inline bool parseDestPos(StringRef s, size_t &pos, bool &ok, APosition &out) {
  if (parseArgPos(s, pos, ok, out))
    return true;
  if (consumeLiteral(s, pos, "AfterArg")) {
    uint8_t argIdx = 0;
    if (!parseIdx(s, pos, ok, argIdx))
      return false;
    out = APosition::getAfterArgPosition(argIdx);
    return true;
  }
  if (consumeLiteral(s, pos, "Ret")) {
    out = APosition::getReturnPosition();
    return true;
  }
  return false;
}

inline bool parseQualifier(StringRef s, size_t &pos, char &q) {
  skipWS(s, pos);
  if (pos >= s.size())
    return false;
  char c = s[pos];
  if (c == 'V' || c == 'D' || c == 'R') {
    q = c;
    ++pos;
    return true;
  }
  return false;
}

inline bool parseCopyDest(StringRef s, size_t &pos, bool &ok, CopyDest &out) {
  APosition p = APosition::getReturnPosition();
  if (!parseDestPos(s, pos, ok, p))
    return false;
  char q = 0;
  if (!parseQualifier(s, pos, q))
    return false;
  switch (q) {
  case 'V':
    out = CopyDest::getValue(p);
    return true;
  case 'D':
    out = CopyDest::getDirectMemory(p);
    return true;
  case 'R':
    out = CopyDest::getReachableMemory(p);
    return true;
  default:
    return false;
  }
}

inline bool parseCopySrc(StringRef s, size_t &pos, bool &ok, CopySource &out) {
  bool isPseudo = false;
  if (consumeLiteral(s, pos, "NULL")) {
    out = CopySource::getNullPointer();
    isPseudo = true;
  } else if (consumeLiteral(s, pos, "UNKNOWN")) {
    out = CopySource::getUniversalPointer();
    isPseudo = true;
  } else if (consumeLiteral(s, pos, "STATIC")) {
    out = CopySource::getStaticPointer();
    isPseudo = true;
  }

  if (isPseudo) {
    size_t saved = pos;
    char unused = 0;
    if (!parseQualifier(s, pos, unused))
      pos = saved;
    return true;
  }

  APosition p = APosition::getReturnPosition();
  if (!parseArgPos(s, pos, ok, p))
    return false;
  char q = 0;
  if (!parseQualifier(s, pos, q))
    return false;
  switch (q) {
  case 'V':
    out = CopySource::getValue(p);
    return true;
  case 'D':
    out = CopySource::getDirectMemory(p);
    return true;
  case 'R':
    out = CopySource::getReachableMemory(p);
    return true;
  default:
    return false;
  }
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
 * Builds a pointer effect table from a configuration file's content.
 *
 * Returns a (table, success) pair.  On parse error the error is reported via
 * llvm::errs() and success is set to false.
 */
ExternalPointerTable
ExternalPointerTable::buildTableImpl(const StringRef &fileContent, bool &ok) {
  ExternalPointerTable extTable;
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

    if (fileContent[pos] == '#') {
      ++pos;
      while (pos < n && fileContent[pos] != '\n')
        ++pos;
      continue;
    }

    StringRef name = parseId(fileContent, pos);
    if (name.empty()) {
      parseError = true;
      errorPos = entryStart;
      break;
    }

    skipWS(fileContent, pos);

    if (consumeLiteral(fileContent, pos, "IGNORE")) {
      auto res = extTable.table.try_emplace(name);
      if (!res.second) {
        llvm::errs()
            << "[ExternalPointerTable] Warning: duplicate entry for '" << name
            << "' — second IGNORE ignored\n";
      }
      continue;
    }

    if (consumeLiteral(fileContent, pos, "DEALLOC")) {
      // TPA currently does not model deallocation effects; treat as no-op.
      auto res = extTable.table.try_emplace(name);
      if (!res.second) {
        llvm::errs()
            << "[ExternalPointerTable] Warning: duplicate entry for '" << name
            << "' — second DEALLOC ignored\n";
      }
      continue;
    }

    if (consumeLiteral(fileContent, pos, "ALLOC")) {
      const size_t afterAlloc = pos;
      skipWS(fileContent, pos);
      APosition sizePos = APosition::getReturnPosition();
      APosition destPos = APosition::getReturnPosition();
      if (parseArgPos(fileContent, pos, ok, sizePos)) {
        const size_t afterSize = pos;
        skipWS(fileContent, pos);
        if (consumeLiteral(fileContent, pos, "OUT")) {
          skipWS(fileContent, pos);
          if (parseArgPos(fileContent, pos, ok, destPos)) {
            extTable.table[name].addEffect(
                PointerEffect::getAllocEffect(sizePos, destPos));
            continue;
          }
        }
        pos = afterSize;
        extTable.table[name].addEffect(PointerEffect::getAllocEffect(sizePos));
        continue;
      }

      pos = afterAlloc;
      skipWS(fileContent, pos);
      if (consumeLiteral(fileContent, pos, "OUT")) {
        skipWS(fileContent, pos);
        if (parseArgPos(fileContent, pos, ok, destPos)) {
          extTable.table[name].addEffect(
              PointerEffect::getAllocEffectWithDest(destPos));
          continue;
        }
      }

      pos = afterAlloc;
      extTable.table[name].addEffect(PointerEffect::getAllocEffect());
      continue;
    }

    if (consumeLiteral(fileContent, pos, "COPY")) {
      skipWS(fileContent, pos);
      CopyDest dest = CopyDest::getValue(APosition::getReturnPosition());
      if (!parseCopyDest(fileContent, pos, ok, dest)) {
        parseError = true;
        errorPos = entryStart;
        break;
      }
      skipWS(fileContent, pos);
      CopySource src = CopySource::getNullPointer();
      if (!parseCopySrc(fileContent, pos, ok, src)) {
        parseError = true;
        errorPos = entryStart;
        break;
      }
      extTable.table[name].addEffect(PointerEffect::getCopyEffect(dest, src));
      continue;
    }

    if (consumeLiteral(fileContent, pos, "EXIT")) {
      extTable.table[name].addEffect(PointerEffect::getExitEffect());
      continue;
    }

    parseError = true;
    errorPos = entryStart;
    break;
  }

  if (parseError || !fileContent.drop_front(pos).ltrim().empty()) {
    size_t line = 1, col = 1;
    getLineAndColumn(fileContent, parseError ? errorPos : pos, line, col);
    llvm::errs() << "[ExternalPointerTable] Error: parsing pointer config file "
                    "failed at line "
                 << line << ", column " << col << "\n";
    ok = false;
  }

  return extTable;
}

/**
 * Builds a pointer effect table from a configuration file's content.
 * Aborts the process on parse error (preserves the original public API).
 */
ExternalPointerTable
ExternalPointerTable::buildTable(const StringRef &fileContent) {
  bool ok = false;
  ExternalPointerTable tbl = buildTableImpl(fileContent, ok);
  if (!ok)
    std::exit(-1);
  return tbl;
}

/**
 * Loads an external pointer table from a file.
 *
 * @param fileName The path to the configuration file
 * @return A fully populated ExternalPointerTable
 */
ExternalPointerTable ExternalPointerTable::loadFromFile(const char *fileName) {
  auto memBuf = util::io::readFileIntoBuffer(fileName);
  return buildTable(memBuf->getBuffer());
}

/**
 * Loads an external pointer table from a file without calling std::exit().
 * Returns false (and reports the error via llvm::errs()) on parse failure,
 * giving the caller a chance to recover.
 *
 * @param fileName  The path to the configuration file
 * @param outTable  Populated on success
 * @return true on success, false on parse error
 */
bool ExternalPointerTable::loadFromFile(const char *fileName,
                                        ExternalPointerTable &outTable) {
  auto memBuf = util::io::readFileIntoBuffer(fileName);
  bool ok = false;
  ExternalPointerTable tbl = buildTableImpl(memBuf->getBuffer(), ok);
  if (ok)
    outTable = std::move(tbl);
  return ok;
}

/**
 * Adds a pointer effect to the table for a specific function.
 * This method is primarily used for testing purposes.
 */
void ExternalPointerTable::addEffect(const llvm::StringRef &name,
                                     PointerEffect &&e) {
  table[name].addEffect(std::move(e));
}

} // namespace annotation
