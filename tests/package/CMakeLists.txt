cmake_minimum_required(VERSION 3.25)
project(InstalledClangWSLConsumer LANGUAGES C CXX)
find_package(ClangWSL 1 REQUIRED CONFIG)
add_executable(clang-wsl-package-check main.cpp)
target_compile_definitions(clang-wsl-package-check PRIVATE
    WSL_EXPECTED_LLVM_VERSION="${LLVM_VERSION_MAJOR}.${LLVM_VERSION_MINOR}.")
target_link_libraries(clang-wsl-package-check PRIVATE ClangWSL::wsl_core ClangWSL::wsl_format)
