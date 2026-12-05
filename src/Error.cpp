#include "wsl/Core.h"

namespace wsl {

char Failure::ID = 0;

Failure::Failure(Status status, std::string file, std::size_t offset, std::string reason)
    : status(status), file(std::move(file)), offset(offset), reason(std::move(reason)) {
}

void Failure::log(llvm::raw_ostream &out) const {
    if (!file.empty()) {
        out << file;
        if (offset != 0)
            out << ':' << offset;
        out << ": ";
    }
    out << reason;
}

std::error_code Failure::convertToErrorCode() const {
    return llvm::inconvertibleErrorCode();
}

} // namespace wsl
