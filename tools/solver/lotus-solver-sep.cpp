#include "Solvers/SeparationLogic/SepSmt2Parser.h"
#include "Solvers/SeparationLogic/SepSolver.h"
#include "Solvers/SeparationLogic/SepTypes.h"

#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

void printUsage(const char *prog) {
  std::cout
      << "Lotus Separation Logic Solver (cvc5-compatible)\n"
      << "Usage: " << prog << " [OPTIONS] [<file.smt2>]\n\n"
      << "Options:\n"
      << "  --produce-models       Enable model generation\n"
      << "  --sep                  Enable separation logic (default)\n"
      << "  --no-sep               Disable separation logic\n"
      << "  --sep-engine=ENGINE    cegar (default), convolution, or auto\n"
      << "  --sep-convolution-method=METHOD  dense (default) or sparse\n"
      << "  --[no-]sep-convolution-singleton  Direct singleton joins (default "
         "on)\n"
      << "  --sep-convolution-max-states=N  Heap state budget (default 65536)\n"
      << "  --sep-min-refine       Only refine innermost assertions\n"
      << "  --sep-pre-skolem-emp   Skolemize negative emp at preprocess\n"
      << "  --incremental          Enable incremental solving\n"
      << "  --help, -h             Show this help message\n";
}

} // namespace

int main(int argc, char **argv) try {
  lotus::sep::TermManager tm;
  lotus::sep::Solver solver(tm);

  std::string inputFile;
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "--help" || arg == "-h") {
      printUsage(argv[0]);
      return 0;
    } else if (arg == "--produce-models" || arg == "-m") {
      solver.setOption("produce-models", "true");
    } else if (arg == "--sep") {
      solver.setOption("sep", "true");
    } else if (arg == "--no-sep") {
      solver.setOption("sep", "false");
    } else if (arg == "--sep-convolution-singleton" ||
               arg == "--no-sep-convolution-singleton") {
      solver.setOption("sep-convolution-singleton",
                       arg == "--sep-convolution-singleton" ? "true" : "false");
    } else if (arg.substr(0, arg.find('=')) == "--sep-engine" ||
               arg.substr(0, arg.find('=')) == "--sep-convolution-method" ||
               arg.substr(0, arg.find('=')) == "--sep-convolution-max-states") {
      auto pos = arg.find('=');
      if (pos == std::string::npos && i + 1 == argc)
        throw lotus::sep::SepException("Missing value for " + arg);
      solver.setOption(arg.substr(2, pos - 2), pos == std::string::npos
                                                   ? argv[++i]
                                                   : arg.substr(pos + 1));
    } else if (arg == "--sep-min-refine") {
      solver.setOption("sep-min-refine", "true");
    } else if (arg == "--sep-pre-skolem-emp") {
      solver.setOption("sep-pre-skolem-emp", "true");
    } else if (arg == "--incremental") {
      solver.setOption("incremental", "true");
    } else if (arg == "--learned-rewrite" || arg == "--finite-model-find" ||
               arg == "--quant-epr" || arg == "--full-saturate-quant") {
      solver.setOption(arg.substr(2), "true");
    } else if (!arg.empty() && arg[0] != '-') {
      inputFile = arg;
    } else {
      std::cerr << "Unknown option: " << arg << "\n";
      return 1;
    }
  }

  lotus::sep::Smt2Runner runner(tm, solver, std::cout, std::cerr);
  if (inputFile.empty()) {
    std::ostringstream ss;
    ss << std::cin.rdbuf();
    return runner.runString(ss.str());
  }
  return runner.runFile(inputFile);
} catch (const lotus::sep::SepException &error) {
  std::cerr << error.what() << '\n';
  return 1;
}
