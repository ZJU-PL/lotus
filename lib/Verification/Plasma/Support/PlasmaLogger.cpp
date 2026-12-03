//===-- Verification/Plasma/Log/PlasmaLogger.cpp ------------------------------===//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Support/PlasmaLogger.h"

#include "llvm/Support/raw_ostream.h"

#include "Verification/Plasma/Support/PlasmaStats.h"

#include <set>
#include <string>

namespace lotus {
namespace plasma {

PlasmaLogLevel PlasmaLogger::current_level_ = PlasmaLogLevel::None;
llvm::raw_ostream *PlasmaLogger::output_stream_ = &llvm::errs();

void PlasmaLogger::setLevel(PlasmaLogLevel level) { current_level_ = level; }

void PlasmaLogger::setOutputStream(llvm::raw_ostream *os) {
  output_stream_ = os ? os : &llvm::errs();
}

void PlasmaLogger::log(PlasmaLogLevel level, const char *prefix,
                     const std::string &msg) {
  if (level > current_level_ || current_level_ == PlasmaLogLevel::None)
    return;
  if (!output_stream_)
    return;
  *output_stream_ << "[plasma] " << prefix << msg << "\n";
  output_stream_->flush();
}

void PlasmaLogger::error(const std::string &msg) {
  log(PlasmaLogLevel::Error, "ERROR: ", msg);
}

void PlasmaLogger::warning(const std::string &msg) {
  log(PlasmaLogLevel::Warning, "WARN:  ", msg);
}

void PlasmaLogger::info(const std::string &msg) {
  log(PlasmaLogLevel::Info, "INFO:  ", msg);
}

void PlasmaLogger::progress(const std::string &msg) {
  log(PlasmaLogLevel::Progress, "", msg);
}

void PlasmaLogger::debug(const std::string &msg) {
  log(PlasmaLogLevel::Debug, "DEBUG: ", msg);
}

void PlasmaLogger::trace(const std::string &msg) {
  log(PlasmaLogLevel::Trace, "TRACE: ", msg);
}

std::string PlasmaLogger::formatLocation(const llvm::Function *F) {
  if (!F)
    return "<unknown>";
  std::string name = F->getName().str();
  return name.empty() ? "<unnamed>" : name;
}

std::string PlasmaLogger::formatLocation(const llvm::BasicBlock *BB) {
  if (!BB)
    return "<unknown>";
  std::string name = BB->getName().str();
  return name.empty() ? "(unnamed)" : name;
}

void PlasmaLogger::logProcedure(const llvm::Function *F,
                              const std::string &action) {
  if (current_level_ < PlasmaLogLevel::Debug)
    return;
  info("Procedure " + formatLocation(F) + ": " + action);
}

void PlasmaLogger::logBlock(const llvm::BasicBlock *BB,
                          const std::string &action) {
  if (current_level_ < PlasmaLogLevel::Trace)
    return;
  trace("Block " + formatLocation(BB) + ": " + action);
}

void PlasmaLogger::printStats(const PlasmaStats &stats) {
  if (!output_stream_)
    return;
  llvm::raw_ostream &OS = *output_stream_;
  OS << "[plasma] Statistics:\n";

  const auto keys = stats.getKeys();
  const auto stopwatches = stats.getStopwatches();
  std::set<std::string> stopwatchSet(stopwatches.begin(), stopwatches.end());

  for (const std::string &key : keys) {
    std::uint64_t val = stats.getValue(key);
    if (val == 0)
      continue;
    OS << "  " << key << ": ";
    if (stopwatchSet.count(key)) {
      // Nanoseconds to milliseconds for readability
      double ms = static_cast<double>(val) / 1e6;
      OS << ms << " ms";
    } else {
      OS << val;
    }
    OS << "\n";
  }
  output_stream_->flush();
}

} // namespace plasma
} // namespace lotus
