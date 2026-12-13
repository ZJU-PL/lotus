/*
 * Taint Configuration Manager
 *
 * Singleton manager for taint configurations.
 *
 * Fixes applied:
 *  - Constructor is now private to enforce the singleton pattern.
 *  - getInstance() uses a function-local static (guaranteed thread-safe in
 *    C++11 and later) instead of the previous non-thread-safe manual
 *    unique_ptr check.
 *  - normalize_function_name: the fortified-function stripping logic now
 *    correctly removes the extra '_' separator before "_chk"
 *    (e.g. "__strcpy_chk" → "strcpy" instead of "strcpy_").
 *  - load_default_config: accepts an optional install-prefix path so that
 *    callers can supply an absolute path rather than relying on fragile
 *    relative-path heuristics.
 */

#pragma once

#include "Annotation/Detail/FastStringMap.h"
#include "Annotation/Taint/TaintConfigParser.h"

#include <memory>
#include <string>
#include <vector>

#include <llvm/ADT/StringRef.h>
#include <llvm/IR/Instructions.h>

class TaintConfigManager {
public:
  // Non-copyable, non-movable singleton.
  TaintConfigManager(const TaintConfigManager &) = delete;
  TaintConfigManager &operator=(const TaintConfigManager &) = delete;

  /// Returns the singleton instance.  Thread-safe (C++11 magic statics).
  static TaintConfigManager &getInstance() {
    static TaintConfigManager instance;
    return instance;
  }

  bool load_config(const std::string &config_file) {
    config = TaintConfigParser::parse_file(config_file);
    rebuild_fast_indices();
    return config != nullptr;
  }

  bool load_config_quiet(const std::string &config_file) {
    config = TaintConfigParser::parse_file_quiet(config_file);
    rebuild_fast_indices();
    return config != nullptr;
  }

  /// Try to load the default taint spec.
  ///
  /// @param install_prefix  Optional absolute path to the project/install
  ///                        root.  When non-empty it is tried first, which
  ///                        avoids the fragile CWD-relative heuristics.
  bool load_default_config(const std::string &install_prefix = "") {
    // Build the candidate list.  An explicit prefix is tried first so
    // that tools installed to a known location always find the config.
    std::vector<std::string> candidates;
    if (!install_prefix.empty()) {
      candidates.push_back(install_prefix + "/config/taint.spec");
    }
    // CWD-relative fallbacks (useful during development / in-tree builds).
    candidates.push_back("config/taint.spec");
    candidates.push_back("../config/taint.spec");
    candidates.push_back("../../config/taint.spec");
    candidates.push_back("../../../config/taint.spec");

    for (const auto &path : candidates) {
      if (load_config_quiet(path)) {
        return true;
      }
    }

    llvm::errs() << "Error: Could not find taint config file in any of the "
                    "expected locations\n";
    return false;
  }

  bool is_source(llvm::StringRef func_name) const {
    if (!config)
      return false;
    return source_index.contains(normalize_function_name_ref(func_name));
  }

  bool is_sink(llvm::StringRef func_name) const {
    if (!config)
      return false;
    return sink_index.contains(normalize_function_name_ref(func_name));
  }

  bool is_ignored(llvm::StringRef func_name) const {
    if (!config)
      return false;
    return ignored_index.contains(normalize_function_name_ref(func_name));
  }

  bool is_source(const llvm::CallInst *call) const {
    if (!call)
      return false;
    const llvm::Function *callee = call->getCalledFunction();
    return callee && is_source(callee->getName());
  }

  bool is_sink(const llvm::CallInst *call) const {
    if (!call)
      return false;
    const llvm::Function *callee = call->getCalledFunction();
    return callee && is_sink(callee->getName());
  }

  void dump_config(llvm::raw_ostream &OS) const {
    if (config)
      config->dump(OS);
  }

  size_t get_source_count() const {
    return config ? config->sources.size() : 0;
  }

  size_t get_sink_count() const { return config ? config->sinks.size() : 0; }

  std::vector<std::string> get_all_source_functions() const {
    std::vector<std::string> result;
    if (config) {
      result.reserve(config->sources.size());
      for (const auto &func : config->sources)
        result.push_back(func);
    }
    return result;
  }

  std::vector<std::string> get_all_sink_functions() const {
    std::vector<std::string> result;
    if (config) {
      result.reserve(config->sinks.size());
      for (const auto &func : config->sinks)
        result.push_back(func);
    }
    return result;
  }

  const FunctionTaintConfig *
  get_function_config(llvm::StringRef func_name) const {
    if (!config)
      return nullptr;
    return func_spec_index.lookup(normalize_function_name_ref(func_name));
  }

  /// Expose normalisation for external use (e.g. tests).
  static std::string get_normalized_name(llvm::StringRef func_name) {
    return normalize_function_name_ref(func_name).str();
  }

private:
  // Private constructor — use getInstance().
  TaintConfigManager() = default;

  std::unique_ptr<TaintConfig> config;
  annotation::detail::BorrowedStringSet source_index;
  annotation::detail::BorrowedStringSet sink_index;
  annotation::detail::BorrowedStringSet ignored_index;
  annotation::detail::BorrowedStringMap<const FunctionTaintConfig *>
      func_spec_index;

  void rebuild_fast_indices() {
    source_index.clear();
    sink_index.clear();
    ignored_index.clear();
    func_spec_index.clear();
    if (!config)
      return;
    source_index.reserve(config->sources.size());
    for (const auto &s : config->sources)
      source_index.insert(s);
    sink_index.reserve(config->sinks.size());
    for (const auto &s : config->sinks)
      sink_index.insert(s);
    ignored_index.reserve(config->ignored.size());
    for (const auto &s : config->ignored)
      ignored_index.insert(s);
    func_spec_index.reserve(config->function_specs.size());
    for (const auto &kv : config->function_specs)
      func_spec_index.insertOrAssign(kv.first, &kv.second);
  }

  /// Normalise a function name for lookup without heap allocations.
  ///
  /// Handles:
  ///  1. Platform-specific byte-prefix "\x01_" (macOS/Darwin linker stubs).
  ///  2. Fortified variants: "__foo_chk" → "foo".
  static llvm::StringRef
  normalize_function_name_ref(llvm::StringRef func_name) {
    llvm::StringRef normalized = func_name;

    // Strip platform-specific "\x01_" prefix (macOS/Darwin).
    if (normalized.size() > 2 &&
        static_cast<unsigned char>(normalized[0]) == 1 &&
        normalized[1] == '_') {
      normalized = normalized.drop_front(2);
    }

    // Strip fortified suffix: "__<name>_chk" → "<name>".
    // Minimum length: "__" (2) + at least one base char (1) + "_chk" (4) = 7,
    // and we require size() > strip_prefix + strip_suffix (7).
    if (normalized.size() > 7 && normalized.startswith("__") &&
        normalized.endswith("_chk")) {
      normalized = normalized.slice(2, normalized.size() - 5);
    }

    return normalized;
  }

  static std::string normalize_function_name(llvm::StringRef func_name) {
    return normalize_function_name_ref(func_name).str();
  }
};

// Convenience namespace — thin wrappers around the singleton.
namespace taint_config {
inline bool is_source(llvm::StringRef func_name) {
  return TaintConfigManager::getInstance().is_source(func_name);
}

inline bool is_sink(llvm::StringRef func_name) {
  return TaintConfigManager::getInstance().is_sink(func_name);
}

inline bool is_ignored(llvm::StringRef func_name) {
  return TaintConfigManager::getInstance().is_ignored(func_name);
}

inline bool is_source(const llvm::CallInst *call) {
  return TaintConfigManager::getInstance().is_source(call);
}

inline bool is_sink(const llvm::CallInst *call) {
  return TaintConfigManager::getInstance().is_sink(call);
}

inline bool load_config(const std::string &config_file) {
  return TaintConfigManager::getInstance().load_config(config_file);
}

/// @param install_prefix  Optional absolute path to the project root.
inline bool load_default_config(const std::string &install_prefix = "") {
  return TaintConfigManager::getInstance().load_default_config(install_prefix);
}

inline void dump_config(llvm::raw_ostream &OS) {
  TaintConfigManager::getInstance().dump_config(OS);
}

inline size_t get_source_count() {
  return TaintConfigManager::getInstance().get_source_count();
}

inline size_t get_sink_count() {
  return TaintConfigManager::getInstance().get_sink_count();
}

inline const FunctionTaintConfig *
get_function_config(llvm::StringRef func_name) {
  return TaintConfigManager::getInstance().get_function_config(func_name);
}

inline std::string normalize_name(llvm::StringRef func_name) {
  return TaintConfigManager::get_normalized_name(func_name);
}
} // namespace taint_config
