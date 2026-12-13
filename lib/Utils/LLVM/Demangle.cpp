#include "Utils/LLVM/Demangle.h"

#include <cstddef>
#include <string>
#include <unordered_map>

namespace DemangleUtils {

namespace {

inline bool isHexDigit(char c) noexcept {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
         (c >= 'A' && c <= 'F');
}

/// Checks whether `name` contains the Rust legacy hash pattern `h[0-9a-fA-F]{16}`.
bool containsRustHashPattern(llvm::StringRef name) noexcept {
  const std::size_t n = name.size();
  if (n < 17)
    return false;
  std::size_t pos = 0;
  while (pos + 17 <= n) {
    pos = name.find('h', pos);
    if (pos == llvm::StringRef::npos || pos + 17 > n)
      return false;
    bool allHex = true;
    for (std::size_t i = 1; i <= 16; ++i) {
      if (!isHexDigit(name[pos + i])) {
        allHex = false;
        pos += i;
        break;
      }
    }
    if (allHex)
      return true;
  }
  return false;
}

/// Checks whether `name` ends with `::h[0-9a-fA-F]{16}`.
bool hasRustHashSuffix(llvm::StringRef name) noexcept {
  const std::size_t n = name.size();
  if (n < 19)
    return false;
  const std::size_t start = n - 19;
  if (name[start] != ':' || name[start + 1] != ':' || name[start + 2] != 'h')
    return false;
  for (std::size_t i = start + 3; i < n; ++i) {
    if (!isHexDigit(name[i]))
      return false;
  }
  return true;
}

inline bool mayBeLlvmMangled(llvm::StringRef name) noexcept {
  if (name.empty())
    return false;
  const char c0 = name[0];
  return c0 == '_' || c0 == '?';
}

/// Single-pass O(N) replacement of Rust special encodings ($LT$, $GT$, ..,
/// $u20$, $u7b$, $u7d$, $u27$, $u5b$, $u5d$). None of the replacement outputs
/// contain '$' or '.', so single-pass left-to-right scanning is identical to
/// sequential replace loops.
void replaceRustEncodingsInPlace(std::string &s) {
  const std::size_t firstSpecial = s.find_first_of("$.");
  if (firstSpecial == std::string::npos)
    return;

  const std::size_t n = s.size();
  std::string out;
  out.reserve(n);
  out.append(s, 0, firstSpecial);

  std::size_t i = firstSpecial;
  while (i < n) {
    const char c = s[i];
    if (c == '.') {
      if (i + 1 < n && s[i + 1] == '.') {
        out.append("::", 2);
        i += 2;
        continue;
      }
      out.push_back(c);
      ++i;
      continue;
    }
    if (c == '$') {
      if (i + 3 < n && s[i + 3] == '$') {
        if (s[i + 1] == 'L' && s[i + 2] == 'T') {
          out.push_back('<');
          i += 4;
          continue;
        }
        if (s[i + 1] == 'G' && s[i + 2] == 'T') {
          out.push_back('>');
          i += 4;
          continue;
        }
      } else if (i + 4 < n && s[i + 1] == 'u' && s[i + 4] == '$') {
        const char h1 = s[i + 2];
        const char h2 = s[i + 3];
        if (h1 == '2' && h2 == '0') {
          out.push_back(' ');
          i += 5;
          continue;
        }
        if (h1 == '7' && h2 == 'b') {
          out.push_back('{');
          i += 5;
          continue;
        }
        if (h1 == '7' && h2 == 'd') {
          out.push_back('}');
          i += 5;
          continue;
        }
        if (h1 == '2' && h2 == '7') {
          out.push_back('\'');
          i += 5;
          continue;
        }
        if (h1 == '5' && h2 == 'b') {
          out.push_back('[');
          i += 5;
          continue;
        }
        if (h1 == '5' && h2 == 'd') {
          out.push_back(']');
          i += 5;
          continue;
        }
      }
    }
    out.push_back(c);
    ++i;
  }
  s.swap(out);
}

constexpr std::size_t kMaxThreadCacheSize = 4096;

std::string demangleUncached(const std::string &mangledName) {
  return llvm::demangle(mangledName);
}

std::string demangleWithCleanupUncached(const std::string &mangledName) {
  std::string demangled =
      mayBeLlvmMangled(mangledName) ? demangle(mangledName) : mangledName;

  if (hasRustHashSuffix(demangled)) {
    demangled.resize(demangled.size() - 19);
  }

  replaceRustEncodingsInPlace(demangled);

  if (!demangled.empty() && demangled[0] == '_' && demangled != mangledName) {
    if (isMangled(llvm::StringRef(mangledName))) {
      demangled.erase(0, 1);
    }
  }

  return demangled;
}

} // namespace

bool isMangled(llvm::StringRef name) {
  // Check for C++ (_Z) or Rust v0 (_R) mangled names.
  if (name.size() > 2 && name[0] == '_' && (name[1] == 'Z' || name[1] == 'R')) {
    return true;
  }

  // Check for Rust legacy mangled names (contain h[0-9a-fA-F]{16}).
  if (containsRustHashPattern(name)) {
    return true;
  }

  // Check for special encodings like $LT$, $GT$, $u20$.
  if (name.find('$') != llvm::StringRef::npos) {
    if (name.contains("$LT$") || name.contains("$GT$") ||
        name.contains("$u20$")) {
      return true;
    }
  }

  return false;
}

bool isMangled(const std::string &name) {
  return isMangled(llvm::StringRef(name));
}

std::string demangle(const std::string &mangledName) {
  if (!mayBeLlvmMangled(mangledName)) {
    return mangledName;
  }

  thread_local std::unordered_map<std::string, std::string> cache;
  auto it = cache.find(mangledName);
  if (it != cache.end()) {
    return it->second;
  }

  std::string result = demangleUncached(mangledName);
  if (cache.size() >= kMaxThreadCacheSize) {
    cache.clear();
  }
  cache.emplace(mangledName, result);
  return result;
}

std::string demangle(llvm::StringRef mangledName) {
  if (!mayBeLlvmMangled(mangledName)) {
    return mangledName.str();
  }
  return demangle(mangledName.str());
}

std::string demangleWithCleanup(const std::string &mangledName) {
  if (mangledName.empty()) {
    return mangledName;
  }

  // Fast path: plain identifiers without mangling prefix, Rust hash suffix, or
  // special encodings need no demangling, cleanup, or cache entry.
  if (!mayBeLlvmMangled(mangledName) &&
      mangledName.find_first_of("$.") == std::string::npos &&
      !hasRustHashSuffix(mangledName)) {
    return mangledName;
  }

  thread_local std::unordered_map<std::string, std::string> cleanupCache;
  auto it = cleanupCache.find(mangledName);
  if (it != cleanupCache.end()) {
    return it->second;
  }

  std::string result = demangleWithCleanupUncached(mangledName);
  if (cleanupCache.size() >= kMaxThreadCacheSize) {
    cleanupCache.clear();
  }
  cleanupCache.emplace(mangledName, result);
  return result;
}

std::string demangleWithCleanup(llvm::StringRef mangledName) {
  if (mangledName.empty()) {
    return {};
  }
  if (!mayBeLlvmMangled(mangledName) &&
      mangledName.find_first_of("$.") == llvm::StringRef::npos &&
      !hasRustHashSuffix(mangledName)) {
    return mangledName.str();
  }
  return demangleWithCleanup(mangledName.str());
}

} // namespace DemangleUtils
