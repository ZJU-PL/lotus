#include "Utils/LLVM/FileUtils.h"

#include <cstring>

#include <llvm/Support/Debug.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/raw_ostream.h>

using namespace llvm;

// Creates a directory and all parent directories if they don't exist.
bool FileUtil::createDirectory(llvm::StringRef Directory) {
  if (llvm::sys::fs::create_directories(Directory)) {
    errs() << "\nFailed to create the directory: " << Directory << "\n";
    return false;
  }
  return true;
}

// Writes content to a file, optionally creating parent directories.
bool FileUtil::writeToFile(llvm::StringRef Path, llvm::StringRef ContentToWrite,
                           bool IsCreateDir) {
  if (IsCreateDir && llvm::sys::path::has_parent_path(Path)) {
    if (!createDirectory(llvm::sys::path::parent_path(Path))) {
      errs() << "\nFailed to write to the file: " << Path
             << " (fail to create parent directory)\n";
      return false;
    }
  }
  int FD;
  if (llvm::sys::fs::openFileForWrite(Path, FD)) {
    errs() << "\nFailed to write to the file: " << Path
           << "(fail to create file)\n";
    return false;
  }
  llvm::raw_fd_ostream os(FD, true);
  os << ContentToWrite;
  os.close();
  return true;
}

// Gets all subdirectories of the given path.
bool FileUtil::getSubDirectories(llvm::StringRef Path,
                                 std::vector<std::string> &SubDirectories) {
  bool IsDir = false;
  if (llvm::sys::fs::is_directory(Path, IsDir)) {
    errs() << "\nFailed to judge the path " << Path << " is a directory\n";
    return false;
  }
  if (!IsDir) {
    errs() << "\n The path " << Path << " is not a directory\n";
    return false;
  }

  std::error_code EC;
  llvm::sys::fs::directory_iterator DirIt(Path, EC);
  llvm::sys::fs::directory_iterator EndIt;
  while (!EC && DirIt != EndIt) {
    bool IsDirResult = false;
    const auto Type = DirIt->type();
    if (Type == llvm::sys::fs::file_type::directory_file) {
      IsDirResult = true;
    } else if (Type == llvm::sys::fs::file_type::type_unknown ||
               Type == llvm::sys::fs::file_type::symlink_file) {
      llvm::sys::fs::is_directory(DirIt->path(), IsDirResult);
    }
    if (IsDirResult) {
      SubDirectories.push_back(DirIt->path());
    }
    DirIt.increment(EC);
  }
  return true;
}

// Reads the entire contents of a file as a string.
std::string FileUtil::readStringFromFile(llvm::StringRef Path,
                                         bool &IsSuccess) {
  auto BufferOrErr = llvm::MemoryBuffer::getFile(Path);
  if (!BufferOrErr) {
    errs() << "\nFailed to read the file: " << Path
           << " (" << BufferOrErr.getError().message() << ")\n";
    IsSuccess = false;
    return "";
  }
  const llvm::StringRef Content = (*BufferOrErr)->getBuffer();
  IsSuccess = true;
  return std::string(Content.data(), Content.size());
}

// Reads the entire contents of a file as a vector of characters.
bool FileUtil::readCharVectorFromFile(llvm::StringRef Path,
                                      std::vector<char> &CharVector) {
  auto BufferOrErr = llvm::MemoryBuffer::getFile(Path);
  if (!BufferOrErr) {
    return false;
  }
  const llvm::StringRef Content = (*BufferOrErr)->getBuffer();
  CharVector.resize(Content.size());
  if (!Content.empty()) {
    std::memcpy(CharVector.data(), Content.data(), Content.size());
  }
  return true;
}

// Returns true if the file or directory exists.
bool FileUtil::isFileExist(llvm::StringRef Path) {
  return llvm::sys::fs::exists(Path);
}

// Extracts the filename from a path using the given separator.
std::string FileUtil::getFileNameFromPath(llvm::StringRef path,
                                          llvm::StringRef separator) {
  size_t found = path.find_last_of(separator);
  if (found != std::string::npos) {
    return path.substr(found + 1).str();
  }
  return path.str();
}