#pragma once

#include "wsl/Source.h"
#include "clang/Tooling/Core/Replacement.h"

namespace wsl {

llvm::Expected<clang::tooling::Replacements> buildEdits(const Source &source,
                                                        const std::vector<Decision> &decisions,
                                                        const std::vector<Extent> &ranges = {},
                                                        bool splitSameLine = false);

llvm::Error validateReplacements(const Source &original,
                                 const clang::tooling::Replacements &changes,
                                 const std::vector<Extent> &ranges = {});

} // namespace wsl
