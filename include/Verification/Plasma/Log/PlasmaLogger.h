//===-- Verification/Plasma/Log/PlasmaLogger.h --------------------------------===//
//
// Configurable logging for Plasma (Symbolic Interpretation with Fluid
// Abstractions). Provides log levels, output stream control, and integration
// with PlasmaStats.
//
//===----------------------------------------------------------------------===//

#pragma once

#include <string>

#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Function.h>
#include <llvm/Support/raw_ostream.h>

namespace lotus {
namespace plasma {

class PlasmaStats;

/// Log levels for Plasma.
enum class PlasmaLogLevel {
  None = 0,
  Error = 1,
  Warning = 2,
  Info = 3,
  Progress = 4, /// Progress messages (e.g., "Building module context...")
  Debug = 5,
  Trace = 6,
};

/// Logger for Plasma with configurable verbosity and output.
class PlasmaLogger {
public:
  static void setLevel(PlasmaLogLevel level);
  static void setOutputStream(llvm::raw_ostream *os);
  static PlasmaLogLevel getLevel() { return current_level_; }
  static llvm::raw_ostream *getOutputStream() { return output_stream_; }

  /// Level-checked logging. Messages are prefixed with [plasma] and level tag.
  static void error(const std::string &msg);
  static void warning(const std::string &msg);
  static void info(const std::string &msg);
  static void progress(const std::string &msg);
  static void debug(const std::string &msg);
  static void trace(const std::string &msg);

  /// Convenience: log if level is enabled.
  static bool isEnabled(PlasmaLogLevel level) {
    return level != PlasmaLogLevel::None && level <= current_level_;
  }

  /// Contextual logging with LLVM IR.
  static void logProcedure(const llvm::Function *F, const std::string &action);
  static void logBlock(const llvm::BasicBlock *BB, const std::string &action);

  /// Write PlasmaStats summary to the current output stream.
  static void printStats(const PlasmaStats &stats);

private:
  static void log(PlasmaLogLevel level, const char *prefix,
                  const std::string &msg);
  static std::string formatLocation(const llvm::Function *F);
  static std::string formatLocation(const llvm::BasicBlock *BB);

  static PlasmaLogLevel current_level_;
  static llvm::raw_ostream *output_stream_;
};

} // namespace plasma
} // namespace lotus

