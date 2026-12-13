

#include "Utils/LLVM/Debug.h"

#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringSet.h>
#include <llvm/Support/CommandLine.h>
#include <llvm/Support/ManagedStatic.h>

using namespace llvm;

// Global debug flag for Popeye analysis.
bool PopeyeDebugFlag = false;

// Currently enabled debug types.
static ManagedStatic<llvm::StringSet<>> PopeyeCurrentDebugType;

// Returns true if the given debug type is currently enabled.
bool isPopeyeCurrentDebugType(const char *DebugType) {
  if (PopeyeCurrentDebugType->empty())
    return true; // debug everything

  return PopeyeCurrentDebugType->count(DebugType) != 0;
}

// Command line option handler for debug types.
struct PopeyeDebugOpt {
  void operator=(const std::string &Val) const {
    if (Val.empty())
      return;
    PopeyeDebugFlag = true;
    SmallVector<StringRef, 8> DbgTypes;
    StringRef(Val).split(DbgTypes, ',', -1, false);
    for (auto DbgType : DbgTypes)
      PopeyeCurrentDebugType->insert(DbgType);
  }
};

// Global instance of the debug option handler.
static PopeyeDebugOpt DebugOptLoc;

static cl::opt<PopeyeDebugOpt, true, cl::parser<std::string>>
    DebugOnly("popeye-debug",
              cl::desc("Enable a specific type of debug output (comma "
                       "separated list of types)"),
              cl::Hidden, cl::ZeroOrMore, cl::value_desc("debug string"),
              cl::location(DebugOptLoc), cl::ValueRequired);
