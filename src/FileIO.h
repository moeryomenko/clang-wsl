#pragma once

#include "wsl/Format.h"

#include <sys/stat.h>

namespace wsl {

struct FileSnapshot {
    std::string path;
    std::string text;
    struct stat identity{};
};

llvm::Expected<FileSnapshot> readFile(llvm::StringRef path);
llvm::Error writeFile(const FileSnapshot &file, llvm::StringRef replacement);

} // namespace wsl
