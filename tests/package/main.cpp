#include "wsl/Format.h"

int main() {
    const auto config = wsl::Config{};
    return wsl::versionMetadata().contains("LLVM 21.1.") &&
                   config.enabled(wsl::Rule::LeadingWhitespace)
               ? 0
               : 1;
}
