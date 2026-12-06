#include "wsl/Format.h"

int main() {
    const auto config = wsl::Config{};
    return wsl::versionMetadata().contains("LLVM " WSL_EXPECTED_LLVM_VERSION ",") &&
                   config.enabled(wsl::Rule::LeadingWhitespace)
               ? 0
               : 1;
}
