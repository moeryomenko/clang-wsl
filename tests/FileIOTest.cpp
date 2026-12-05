#include "FileIO.h"

#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <source_location>
#include <unistd.h>

namespace {

void check(bool condition, std::source_location location = std::source_location::current()) {
    if (!condition) {
        llvm::errs() << location.file_name() << ':' << location.line() << ": check failed\n";
        std::exit(1);
    }
}

struct Workspace {
    llvm::SmallString<128> path;

    Workspace() {
        check(!llvm::sys::fs::createUniqueDirectory("clang-wsl-io", path));
    }

    ~Workspace() {
        llvm::sys::fs::remove_directories(path);
    }
};

} // namespace

int main() {
    Workspace workspace;
    const auto path = (std::filesystem::path(workspace.path.str().str()) / "test.cpp").string();
    std::ofstream(path) << "before";
    auto initial = wsl::readFile(path);
    check(static_cast<bool>(initial));

    std::ofstream(path) << "concurrent";
    auto error = wsl::writeFile(*initial, "formatted");
    check(static_cast<bool>(error));
    llvm::handleAllErrors(std::move(error), [](const wsl::Failure &failure) {
        check(failure.status == wsl::Status::Safety);
    });
    auto current = wsl::readFile(path);
    check(current && current->text == "concurrent");

    if (::geteuid() != 0) {
        check(::chmod(workspace.path.c_str(), 0500) == 0);
        auto denied = wsl::writeFile(*current, "formatted");
        check(::chmod(workspace.path.c_str(), 0700) == 0);
        check(static_cast<bool>(denied));
        llvm::handleAllErrors(std::move(denied), [](const wsl::Failure &failure) {
            check(failure.status == wsl::Status::IO);
        });
    }

    check(!wsl::writeFile(*current, "success"));
    auto finalRead = wsl::readFile(path);
    check(finalRead && finalRead->text == "success");
    check(std::distance(std::filesystem::directory_iterator(workspace.path.str().str()),
                        std::filesystem::directory_iterator()) == 1);
}
