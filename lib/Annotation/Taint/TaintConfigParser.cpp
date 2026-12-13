/*
 * Taint Configuration Parser Implementation
 */

#include "Annotation/Taint/TaintConfigParser.h"

#include <cctype>
#include <limits>

#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/raw_ostream.h>

namespace {
static inline bool parseSignedInt(llvm::StringRef s, int &out) {
  size_t i = 0;
  const size_t n = s.size();
  while (i < n && std::isspace(static_cast<unsigned char>(s[i])))
    ++i;
  if (i >= n)
    return false;
  bool neg = false;
  if (s[i] == '-' || s[i] == '+') {
    neg = (s[i] == '-');
    ++i;
  }
  if (i >= n || s[i] < '0' || s[i] > '9')
    return false;
  long long val = 0;
  while (i < n && s[i] >= '0' && s[i] <= '9') {
    val = val * 10 + (s[i] - '0');
    if (!neg && val > std::numeric_limits<int>::max())
      return false;
    if (neg && -val < std::numeric_limits<int>::min())
      return false;
    ++i;
  }
  out = static_cast<int>(neg ? -val : val);
  return true;
}
} // namespace

std::unique_ptr<TaintConfig>
TaintConfigParser::parse_default(const std::string &install_prefix) {
  if (!install_prefix.empty()) {
    if (auto config =
            parse_file_quiet(install_prefix + "/share/lotus/config/taint.spec"))
      return config;
    if (auto config =
            parse_file_quiet(install_prefix + "/config/taint.spec"))
      return config;
  }
  for (const char *path : {"config/taint.spec", "../config/taint.spec",
                           "../../config/taint.spec",
                           "../../../config/taint.spec"}) {
    if (auto config = parse_file_quiet(path))
      return config;
  }
  return nullptr;
}

void TaintConfig::dump(llvm::raw_ostream &OS) const {
  OS << "Sources: " << sources.size() << ", Sinks: " << sinks.size()
     << ", Ignored: " << ignored.size()
     << ", Function specs: " << function_specs.size() << "\n";
}

std::unique_ptr<TaintConfig>
TaintConfigParser::parse_file(const std::string &filename) {
  auto bufferOrErr = llvm::MemoryBuffer::getFile(filename);
  if (!bufferOrErr) {
    llvm::errs() << "Error: Could not open taint config file: " << filename
                 << "\n";
    return nullptr;
  }
  return parse_string((*bufferOrErr)->getBuffer());
}

std::unique_ptr<TaintConfig>
TaintConfigParser::parse_file_quiet(const std::string &filename) {
  auto bufferOrErr = llvm::MemoryBuffer::getFile(filename);
  if (!bufferOrErr) {
    return nullptr;
  }
  return parse_string((*bufferOrErr)->getBuffer());
}

std::unique_ptr<TaintConfig>
TaintConfigParser::parse_string(llvm::StringRef content) {
  auto config = std::make_unique<TaintConfig>();
  llvm::SmallVector<llvm::StringRef, 16> tokens;
  llvm::StringRef remaining = content;

  while (!remaining.empty()) {
    auto splitLine = remaining.split('\n');
    llvm::StringRef line = splitLine.first;
    remaining = splitLine.second;
    if (!line.empty() && line.back() == '\r')
      line = line.drop_back();
    parse_line(trim(line), *config, tokens);
  }

  return config;
}

void TaintConfigParser::parse_line(
    llvm::StringRef line, TaintConfig &config,
    llvm::SmallVectorImpl<llvm::StringRef> &tokens) {
  if (line.empty() || line.front() == '#')
    return;

  split(line, tokens);
  if (tokens.size() < 2)
    return;

  llvm::StringRef directive = tokens[0];
  std::string func_name = tokens[1].str();

  if (directive == "SANITIZER") {
    config.sanitizers.insert(std::move(func_name));
  } else if (directive == "SOURCE") {
    config.sources.insert(func_name);
    FunctionTaintConfig *func_cfg = nullptr;

    for (size_t i = 2; i + 3 <= tokens.size(); i += 3) {
      TaintSpec spec;
      if (parse_taint_spec(tokens[i], tokens[i + 1], tokens[i + 2], spec)) {
        if (!func_cfg)
          func_cfg = &config.function_specs[func_name];
        func_cfg->source_specs.push_back(spec);
      }
    }
  } else if (directive == "SINK") {
    config.sinks.insert(func_name);
    FunctionTaintConfig *func_cfg = nullptr;

    // Parse sink specifications.
    // Most sink specs use the compact 2-token form:
    //   SINK printf Arg0 D
    // where the taint type is implicitly "T".
    // Keep support for an explicit 3-token form as well.
    for (size_t i = 2; i < tokens.size();) {
      TaintSpec spec;
      bool parsed = false;
      size_t advance = 0;

      if (i + 3 <= tokens.size() &&
          (tokens[i + 2] == "T" || tokens[i + 2] == "U")) {
        parsed = parse_taint_spec(tokens[i], tokens[i + 1], tokens[i + 2], spec);
        advance = 3;
      } else if (i + 2 <= tokens.size()) {
        parsed = parse_taint_spec(tokens[i], tokens[i + 1], "T", spec);
        advance = 2;
      } else {
        break;
      }

      if (parsed) {
        if (!func_cfg)
          func_cfg = &config.function_specs[func_name];
        func_cfg->sink_specs.push_back(spec);
      }
      i += advance;
    }
  } else if (directive == "IGNORE") {
    config.ignored.insert(std::move(func_name));
  } else if (directive == "PIPE") {
    // Parse pipe specifications: PIPE func_name <from_loc> <from_access>
    // <to_loc> <to_access> Requires exactly 6 tokens (directive + func + 4 spec
    // tokens).
    if (tokens.size() < 6) {
      llvm::errs() << "[TaintConfigParser] Warning: PIPE for '" << func_name
                   << "' requires 6 tokens, got " << tokens.size()
                   << " — entry skipped\n";
      return;
    }
    PipeSpec pipe_spec;
    // The shipped syntax is PIPE <dst_loc> <dst_access> <src_loc> <src_access>.
    // Normalize it into PipeSpec's semantic fields: from=source,
    // to=destination.
    if (!parse_taint_spec(tokens[4], tokens[5], "T", pipe_spec.from)) {
      llvm::errs() << "[TaintConfigParser] Warning: PIPE for '" << func_name
                   << "' has invalid source spec — entry skipped\n";
      return;
    }
    if (!parse_taint_spec(tokens[2], tokens[3], "T", pipe_spec.to)) {
      llvm::errs() << "[TaintConfigParser] Warning: PIPE for '" << func_name
                   << "' has invalid destination spec — entry skipped\n";
      return;
    }
    config.function_specs[std::move(func_name)].pipe_specs.push_back(pipe_spec);
  }
}

void TaintConfigParser::split(llvm::StringRef str,
                              llvm::SmallVectorImpl<llvm::StringRef> &tokens) {
  tokens.clear();
  const size_t n = str.size();
  size_t i = 0;
  while (i < n) {
    while (i < n && std::isspace(static_cast<unsigned char>(str[i])))
      ++i;
    if (i >= n)
      break;
    const size_t start = i;
    while (i < n && !std::isspace(static_cast<unsigned char>(str[i])))
      ++i;
    tokens.push_back(str.slice(start, i));
  }
}

llvm::StringRef TaintConfigParser::trim(llvm::StringRef str) {
  size_t start = 0;
  const size_t n = str.size();
  while (start < n &&
         (str[start] == ' ' || str[start] == '\t' || str[start] == '\r' ||
          str[start] == '\n'))
    ++start;
  if (start == n)
    return llvm::StringRef();
  size_t end = n;
  while (end > start &&
         (str[end - 1] == ' ' || str[end - 1] == '\t' ||
          str[end - 1] == '\r' || str[end - 1] == '\n'))
    --end;
  return str.slice(start, end);
}

bool TaintConfigParser::parse_taint_spec(llvm::StringRef location_token,
                                         llvm::StringRef access_token,
                                         llvm::StringRef taint_token,
                                         TaintSpec &spec) {
  // Parse location (Arg0, AfterArg1, Ret, etc.)
  if (location_token == "Ret") {
    spec.location = TaintSpec::RET;
    spec.arg_index = -1;
  } else if (location_token.consume_front("AfterArg")) {
    spec.location = TaintSpec::AFTER_ARG;
    if (!parseSignedInt(location_token, spec.arg_index))
      return false;
  } else if (location_token.consume_front("Arg")) {
    spec.location = TaintSpec::ARG;
    if (!parseSignedInt(location_token, spec.arg_index))
      return false;
  } else {
    return false;
  }

  // Parse access mode.
  // 'V' = direct value; 'D' = direct (dereferenced) memory; 'R' = reachable
  // memory. Previously 'D' and 'R' were both mapped to DEREF, losing the
  // distinction.
  if (access_token.size() != 1)
    return false;
  switch (access_token[0]) {
  case 'V':
    spec.access_mode = TaintSpec::VALUE;
    break;
  case 'D':
    spec.access_mode = TaintSpec::DIRECT_DEREF;
    break;
  case 'R':
    spec.access_mode = TaintSpec::REACHABLE_DEREF;
    break;
  default:
    return false;
  }

  // Parse taint type (T = tainted, U = uninitialized)
  if (taint_token.size() != 1)
    return false;
  switch (taint_token[0]) {
  case 'T':
    spec.taint_type = TaintSpec::TAINTED;
    break;
  case 'U':
    spec.taint_type = TaintSpec::UNINITIALIZED;
    break;
  default:
    return false;
  }

  return true;
}
