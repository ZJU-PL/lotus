#include "Solvers/Bags/BagSmt2.h"

#include <fstream>
#include <iostream>
#include <string>

int main(int argc, char **argv) try {
  lotus::bags::Options options;
  std::string path;
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "--help" || arg == "-h") {
      std::cout
          << "Usage: lotus-solver-bags [--produce-models] [--incremental] "
             "[--max-support=N] [--tlimit-per=MS] [file.smt2|-]\n";
      return 0;
    }
    if (arg == "--produce-models" || arg == "-m")
      options.produceModels = true;
    else if (arg.rfind("--max-support=", 0) == 0)
      options.maxSupport = std::stoul(arg.substr(14));
    else if (arg.rfind("--tlimit-per=", 0) == 0)
      options.timeoutMs = std::stoul(arg.substr(13));
    else if (arg == "--incremental" || arg == "--bags" ||
             arg == "--lang=smt2" || arg == "-q" || arg == "--quiet")
      continue;
    else if (path.empty() && (arg == "-" || arg.at(0) != '-'))
      path = arg;
    else
      throw std::invalid_argument("Unexpected argument: " + arg);
  }
  if (path.empty() || path == "-")
    return lotus::bags::runSmt2(std::cin, std::cout, options);
  std::ifstream input(path);
  if (!input)
    throw std::runtime_error("Cannot open " + path);
  return lotus::bags::runSmt2(input, std::cout, options);
} catch (const std::exception &error) {
  std::cerr << error.what() << '\n';
  return 1;
}
