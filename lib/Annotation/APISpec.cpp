#include "Annotation/APISpec.h"

#include <cctype>
#include <limits>

#include <llvm/ADT/StringSwitch.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/raw_ostream.h>

using namespace lotus;

namespace {
static inline bool isAsciiSpace(char c) {
  return std::isspace(static_cast<unsigned char>(c)) != 0;
}

static inline llvm::StringRef trimRef(llvm::StringRef s) {
  size_t b = 0;
  const size_t n = s.size();
  while (b < n && isAsciiSpace(s[b]))
    ++b;
  size_t e = n;
  while (e > b && isAsciiSpace(s[e - 1]))
    --e;
  return s.slice(b, e);
}

static inline llvm::StringRef nextToken(llvm::StringRef &s) {
  const size_t n = s.size();
  size_t i = 0;
  while (i < n && isAsciiSpace(s[i]))
    ++i;
  if (i == n) {
    s = llvm::StringRef();
    return llvm::StringRef();
  }
  size_t start = i;
  while (i < n && !isAsciiSpace(s[i]))
    ++i;
  llvm::StringRef tok = s.slice(start, i);
  s = s.drop_front(i);
  return tok;
}

static inline bool parseBoundedArgIndex(llvm::StringRef suffix, int &idx,
                                        bool warnOutOfRange) {
  if (suffix.empty())
    return false;
  size_t pos = 0;
  bool negative = false;
  if (suffix[0] == '-' || suffix[0] == '+') {
    negative = (suffix[0] == '-');
    pos = 1;
    if (pos == suffix.size())
      return false;
  }
  long long val = 0;
  bool overflow = false;
  for (; pos < suffix.size(); ++pos) {
    char c = suffix[pos];
    if (c < '0' || c > '9')
      return false;
    if (!overflow) {
      val = val * 10 + (c - '0');
      if (val > 256)
        overflow = true;
    }
  }
  if (negative)
    val = -val;
  if (overflow || val < 0 || val > 255) {
    if (warnOutOfRange) {
      llvm::errs() << "[APISpec] Warning: argument index " << suffix
                   << " out of range [0,255]\n";
    }
    return false;
  }
  idx = static_cast<int>(val);
  return true;
}
} // namespace

// Converts a string token to a SpecOpKind enum value.
// Returns false via the out-parameter if the token is unrecognised.
static bool toOpKind(llvm::StringRef tok, SpecOpKind &out) {
  if (tok == "IGNORE") {
    out = SpecOpKind::Ignore;
    return true;
  }
  if (tok == "ALLOC") {
    out = SpecOpKind::Alloc;
    return true;
  }
  if (tok == "DEALLOC") {
    out = SpecOpKind::Dealloc;
    return true;
  }
  if (tok == "COPY") {
    out = SpecOpKind::Copy;
    return true;
  }
  if (tok == "EXIT") {
    out = SpecOpKind::Exit;
    return true;
  }
  if (tok == "MOD") {
    out = SpecOpKind::Mod;
    return true;
  }
  if (tok == "REF") {
    out = SpecOpKind::Ref;
    return true;
  }
  return false;
}

// Converts a string to a QualifierKind enum value.
static QualifierKind toQualifier(llvm::StringRef q) {
  if (q.size() == 1) {
    switch (q[0]) {
    case 'V':
      return QualifierKind::Value;
    case 'R':
      return QualifierKind::Region;
    case 'D':
      return QualifierKind::Data;
    default:
      break;
    }
  }
  return QualifierKind::Unknown;
}

APISpec::APISpec(const APISpec &other) : nameToSpec(other.nameToSpec) {
  rebuildLookupIndex();
}

APISpec &APISpec::operator=(const APISpec &other) {
  if (this != &other) {
    nameToSpec = other.nameToSpec;
    rebuildLookupIndex();
  }
  return *this;
}

void APISpec::rebuildLookupIndex() {
  lookupIndex.clear();
  lookupIndex.reserve(nameToSpec.size());
  for (auto &kv : nameToSpec)
    lookupIndex.insertOrAssign(kv.first, &kv.second);
}

FunctionSpec &APISpec::getOrCreateSpec(llvm::StringRef name) {
  if (FunctionSpec *const *existing = lookupIndex.findPtr(name))
    return **existing;
  auto it = nameToSpec.emplace(name.str(), FunctionSpec{}).first;
  if (it->second.functionName.empty())
    it->second.functionName = it->first;
  lookupIndex.insertOrAssign(it->first, &it->second);
  return it->second;
}

// Parses a line from the API specification file.
// Returns true if parsing was successful, false otherwise.
bool APISpec::parseLine(llvm::StringRef line, llvm::StringRef &outFunc,
                        SpecOpKind &outOp,
                        llvm::SmallVectorImpl<llvm::StringRef> &outTokens) {
  outFunc = llvm::StringRef();
  outTokens.clear();

  llvm::StringRef s = trimRef(line);
  if (s.empty() || s.front() == '#')
    return false;

  llvm::StringRef func = nextToken(s);
  if (func.empty())
    return false;
  llvm::StringRef op = nextToken(s);
  if (op.empty())
    return false;

  if (!toOpKind(op, outOp)) {
    llvm::errs() << "[APISpec] Warning: unrecognised op '" << op
                 << "' for function '" << func << "' — line skipped\n";
    return false;
  }

  outFunc = func;

  while (true) {
    llvm::StringRef tok = nextToken(s);
    if (tok.empty())
      break;
    outTokens.push_back(tok);
  }
  return true;
}

// Parses a value selector token (e.g., "Ret", "Arg0", "AfterArg2").
// Returns an invalid selector (isValid=false) on any parse error.
ValueSelector APISpec::parseSelector(llvm::StringRef token) {
  if (token == "Ret")
    return ValueSelector{SelectorKind::Ret, -1, true};
  if (token == "STATIC")
    return ValueSelector{SelectorKind::Static, -1, true};
  if (token == "NULL")
    return ValueSelector{SelectorKind::Null, -1, true};

  llvm::StringRef rest = token;
  if (rest.consume_front("AfterArg")) {
    int idx = -1;
    if (!parseBoundedArgIndex(rest, idx, true)) {
      llvm::errs() << "[APISpec] Warning: malformed selector '" << token
                   << "'\n";
      return ValueSelector{SelectorKind::Ret, -1, false};
    }
    return ValueSelector{SelectorKind::AfterArg, idx, true};
  }

  if (rest.consume_front("Arg")) {
    int idx = -1;
    if (!parseBoundedArgIndex(rest, idx, true)) {
      llvm::errs() << "[APISpec] Warning: malformed selector '" << token
                   << "'\n";
      return ValueSelector{SelectorKind::Ret, -1, false};
    }
    return ValueSelector{SelectorKind::Arg, idx, true};
  }

  llvm::errs() << "[APISpec] Warning: unrecognised selector '" << token
               << "'\n";
  return ValueSelector{SelectorKind::Ret, -1, false};
}

// Parses a qualifier token (V, R, D).
QualifierKind APISpec::parseQualifier(llvm::StringRef token) {
  return toQualifier(token);
}

// Applies ALLOC operation to a function specification.
void APISpec::applyAlloc(FunctionSpec &spec,
                         const llvm::SmallVectorImpl<llvm::StringRef> &tokens) {
  spec.isAllocator = true;
  AllocEffect eff;
  eff.sizeArgIndex = -1;
  // Some ALLOC lines provide an ArgN hint, e.g., "malloc ALLOC Arg0".
  if (!tokens.empty()) {
    llvm::StringRef hint = tokens[0];
    if (hint.consume_front("Arg")) {
      int val = -1;
      if (parseBoundedArgIndex(hint, val, false))
        eff.sizeArgIndex = val;
    }
  }
  // Optional output destination, e.g. "posix_memalign ALLOC Arg2 OUT Arg0".
  if (tokens.size() >= 3 && tokens[1] == "OUT") {
    const ValueSelector destination = parseSelector(tokens[2]);
    if (!destination.isValid || destination.kind != SelectorKind::Arg) {
      llvm::errs() << "[APISpec] Warning: invalid allocation destination for '"
                   << spec.functionName << "' — entry skipped\n";
      return;
    }
    eff.destinationArgIndex = destination.index;
  }
  spec.allocs.push_back(eff);
}

// Applies COPY operation to a function specification.
// Returns false and emits a warning if the token count is insufficient.
bool APISpec::applyCopy(FunctionSpec &spec,
                        const llvm::SmallVectorImpl<llvm::StringRef> &tokens) {
  // Expect pattern: COPY <DstSel> <DstQual> <SrcSel> <SrcQual>
  if (tokens.size() < 4) {
    llvm::errs() << "[APISpec] Warning: COPY for '" << spec.functionName
                 << "' requires 4 tokens (DstSel DstQual SrcSel SrcQual), got "
                 << tokens.size() << " — entry skipped\n";
    return false;
  }
  ValueSelector dstSel = parseSelector(tokens[0]);
  auto dstQ = parseQualifier(tokens[1]);
  ValueSelector srcSel = parseSelector(tokens[2]);
  auto srcQ = parseQualifier(tokens[3]);
  if (!dstSel.isValid || !srcSel.isValid) {
    llvm::errs() << "[APISpec] Warning: COPY for '" << spec.functionName
                 << "' has invalid selector — entry skipped\n";
    return false;
  }
  spec.copies.push_back(CopyEffect{dstSel, dstQ, srcSel, srcQ});
  return true;
}

// Marks a function as ignored in the specification.
void APISpec::applyIgnore(FunctionSpec &spec) { spec.isIgnored = true; }

// Marks a function as a deallocator in the specification.
void APISpec::applyDealloc(FunctionSpec &spec) { spec.isDeallocator = true; }

// Marks a function as an exit function in the specification.
void APISpec::applyExit(FunctionSpec &spec) { spec.isExit = true; }

// Applies MOD or REF operation to a function specification.
// Returns false and emits a warning if the token count is insufficient.
bool APISpec::applyModRef(FunctionSpec &spec, SpecOpKind op,
                          const llvm::SmallVectorImpl<llvm::StringRef> &tokens) {
  // Expect: (MOD|REF) <Sel> <Qual>
  if (tokens.size() < 2) {
    llvm::errs() << "[APISpec] Warning: MOD/REF for '" << spec.functionName
                 << "' requires 2 tokens (Sel Qual), got " << tokens.size()
                 << " — entry skipped\n";
    return false;
  }
  ValueSelector sel = parseSelector(tokens[0]);
  auto q = parseQualifier(tokens[1]);
  if (!sel.isValid) {
    llvm::errs() << "[APISpec] Warning: MOD/REF for '" << spec.functionName
                 << "' has invalid selector — entry skipped\n";
    return false;
  }
  spec.modref.push_back(ModRefEffect{op, sel, q});
  return true;
}

// Checks for conflicting flags on a FunctionSpec and warns.
static void warnConflicts(const FunctionSpec &spec) {
  if (spec.isIgnored &&
      (spec.isAllocator || spec.isDeallocator || spec.isExit ||
       !spec.copies.empty() || !spec.modref.empty())) {
    llvm::errs() << "[APISpec] Warning: function '" << spec.functionName
                 << "' is marked IGNORE but also has other effects — "
                    "IGNORE will take precedence for isIgnored queries\n";
  }
}

// Loads API specification from a single file.
bool APISpec::loadFile(const std::string &path, std::string &errorMessage) {
  errorMessage.clear();
  auto bufferOrErr = llvm::MemoryBuffer::getFile(path);
  if (!bufferOrErr) {
    errorMessage = "Failed to open spec file: " + path;
    return false;
  }
  llvm::StringRef remaining = (*bufferOrErr)->getBuffer();
  llvm::SmallVector<llvm::StringRef, 8> toks;
  while (!remaining.empty()) {
    auto split = remaining.split('\n');
    llvm::StringRef line = split.first;
    remaining = split.second;
    if (!line.empty() && line.back() == '\r')
      line = line.drop_back();

    llvm::StringRef func;
    SpecOpKind op;
    if (!parseLine(line, func, op, toks))
      continue;
    auto &spec = getOrCreateSpec(func);
    switch (op) {
    case SpecOpKind::Ignore:
      applyIgnore(spec);
      break;
    case SpecOpKind::Exit:
      applyExit(spec);
      break;
    case SpecOpKind::Alloc:
      applyAlloc(spec, toks);
      break;
    case SpecOpKind::Dealloc:
      applyDealloc(spec);
      break;
    case SpecOpKind::Copy:
      applyCopy(spec, toks);
      break;
    case SpecOpKind::Mod:
    case SpecOpKind::Ref:
      applyModRef(spec, op, toks);
      break;
    }
    warnConflicts(spec);
  }
  return true;
}

// Loads API specifications from multiple files.
bool APISpec::loadFiles(const std::vector<std::string> &paths,
                        std::string &errorMessage) {
  for (const auto &p : paths) {
    std::string err;
    if (!loadFile(p, err)) {
      errorMessage = err;
      return false;
    }
  }
  return true;
}

// Returns the copy effects for the given function.
std::vector<CopyEffect>
APISpec::getCopies(llvm::StringRef functionName) const {
  auto *s = get(functionName);
  if (!s)
    return {};
  return s->copies;
}

// Returns the mod/ref effects for the given function.
std::vector<ModRefEffect>
APISpec::getModRefs(llvm::StringRef functionName) const {
  auto *s = get(functionName);
  if (!s)
    return {};
  return s->modref;
}

void APISpec::addOrReplaceSpec(const FunctionSpec &spec) {
  if (spec.functionName.empty())
    return;
  auto res = nameToSpec.emplace(spec.functionName, spec);
  if (!res.second)
    res.first->second = spec;
  lookupIndex.insertOrAssign(res.first->first, &res.first->second);
}
