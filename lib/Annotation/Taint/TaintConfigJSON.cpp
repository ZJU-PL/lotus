#include "Annotation/Taint/TaintConfigParser.h"

#include <algorithm>
#include <limits>

#include <llvm/ADT/SmallVector.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/MemoryBuffer.h>

using namespace llvm;

bool TaintConfig::loadJSONFile(const std::string &path, std::string &error) {
  auto buffer = MemoryBuffer::getFile(path);
  if (!buffer) {
    error = buffer.getError().message();
    return false;
  }
  return loadJSONString((*buffer)->getBuffer(), error);
}

bool TaintConfig::loadJSONString(StringRef content, std::string &error,
                                 bool sortArgumentIndices) {
  auto parsed = json::parse(content);
  if (!parsed) {
    error = toString(parsed.takeError());
    return false;
  }
  auto *root = parsed->getAsObject();
  if (!root) {
    error = "Taint contract must be a JSON object";
    return false;
  }
  if (auto *names = root->getArray("taint-return-as-source")) {
    for (const auto &entry : *names) {
      auto name = entry.getAsString();
      if (!name)
        continue;
      std::string nameStr = name->str();
      sources.insert(nameStr);
      TaintSpec model;
      model.location = TaintSpec::RET;
      function_specs[std::move(nameStr)].source_specs.push_back(model);
    }
  }
  for (StringRef key : {StringRef("taint-argument-as-source"),
                       StringRef("taint-sink")}) {
    auto *functions = root->getObject(key);
    if (!functions)
      continue;
    bool source = key == "taint-argument-as-source";
    llvm::SmallVector<int, 8> indices;
    for (auto &entry : *functions) {
      auto *array = entry.second.getAsArray();
      if (!array)
        continue;
      std::string name = entry.first.str();
      (source ? sources : sinks).insert(name);
      if (source)
        argument_source_functions.insert(name);
      auto &record = function_specs[std::move(name)];
      auto &models = source ? record.source_specs : record.sink_specs;
      indices.clear();
      indices.reserve(array->size());
      for (const auto &value : *array)
        if (auto index = value.getAsInteger())
          if (*index > std::numeric_limits<int>::min() &&
              *index <= std::numeric_limits<int>::max())
            indices.push_back(static_cast<int>(*index));
      if (sortArgumentIndices) {
        std::sort(indices.begin(), indices.end());
        indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
      }
      models.reserve(models.size() + indices.size());
      for (int index : indices) {
        TaintSpec model;
        model.location = index < 0 ? TaintSpec::AFTER_ARG : TaintSpec::ARG;
        model.arg_index = index < 0 ? -index : index;
        models.push_back(model);
      }
    }
  }
  if (auto *rows = root->getArray("taint-exception")) {
    for (const auto &row : *rows) {
      auto *entry = row.getAsArray();
      if (!entry || entry->size() != 4)
        continue;
      auto srcName = (*entry)[0].getAsString();
      auto srcIdx = (*entry)[1].getAsInteger();
      auto dstName = (*entry)[2].getAsString();
      auto dstIdx = (*entry)[3].getAsInteger();
      if (!srcName || !srcIdx || !dstName || !dstIdx)
        continue;
      exceptions[{srcName->str(), static_cast<int>(*srcIdx)}].insert(
          {dstName->str(), static_cast<int>(*dstIdx)});
    }
  }
  error.clear();
  return true;
}
