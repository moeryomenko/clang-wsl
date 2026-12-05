#include "FileIO.h"

#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

namespace wsl {
namespace {
class Descriptor {
  public:
    explicit Descriptor(int fd) : fd(fd) {
    }

    Descriptor(const Descriptor &) = delete;
    Descriptor &operator=(const Descriptor &) = delete;

    ~Descriptor() {
        if (fd >= 0)
            ::close(fd);
    }

    int get() const {
        return fd;
    }

    int close() {
        const auto result = ::close(fd);
        fd = -1;
        return result;
    }

  private:
    int fd;
};

struct TempFile {
    std::string name;

    ~TempFile() {
        if (!name.empty())
            ::unlink(name.c_str());
    }
};

llvm::Error io(llvm::StringRef path, llvm::StringRef operation, int error = errno) {
    return llvm::make_error<Failure>(Status::IO, path.str(), 0,
                                     operation.str() + ": " +
                                         std::error_code(error, std::generic_category()).message());
}

bool unchanged(const struct stat &left, const struct stat &right) {
#if defined(__APPLE__)
    const auto &lm = left.st_mtimespec, &rm = right.st_mtimespec;
    const auto &lc = left.st_ctimespec, &rc = right.st_ctimespec;
#else
    const auto &lm = left.st_mtim, &rm = right.st_mtim;
    const auto &lc = left.st_ctim, &rc = right.st_ctim;
#endif
    return left.st_dev == right.st_dev && left.st_ino == right.st_ino &&
           left.st_mode == right.st_mode && left.st_size == right.st_size &&
           lm.tv_sec == rm.tv_sec && lm.tv_nsec == rm.tv_nsec && lc.tv_sec == rc.tv_sec &&
           lc.tv_nsec == rc.tv_nsec;
}

llvm::Error concurrent(llvm::StringRef file) {
    return llvm::make_error<Failure>(Status::Safety, file.str(), 0,
                                     "source changed during formatting");
}
} // namespace

llvm::Expected<FileSnapshot> readFile(llvm::StringRef file) {
    FileSnapshot snapshot;
    snapshot.path = file.str();
    Descriptor input(::open(snapshot.path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (input.get() < 0)
        return io(file, "open");
    if (::fstat(input.get(), &snapshot.identity) != 0)
        return io(file, "stat");
    if (!S_ISREG(snapshot.identity.st_mode))
        return io(file, "expected a regular file", EINVAL);
    char buffer[8192];
    for (;;) {
        const auto count = ::read(input.get(), buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0)
            return io(file, "read");
        if (count == 0)
            break;
        snapshot.text.append(buffer, static_cast<std::size_t>(count));
    }
    struct stat afterRead{};
    if (::fstat(input.get(), &afterRead) != 0)
        return io(file, "stat after read");
    if (!unchanged(snapshot.identity, afterRead))
        return concurrent(file);
    return snapshot;
}

llvm::Error writeFile(const FileSnapshot &file, llvm::StringRef replacement) {
    if (replacement == file.text)
        return llvm::Error::success();
    TempFile temp{file.path + ".wsl-XXXXXX"};
    const int raw = ::mkstemp(temp.name.data());
    if (raw < 0) {
        temp.name.clear();
        return io(file.path, "create temporary sibling");
    }
    Descriptor output(raw);
    while (!replacement.empty()) {
        const auto written = ::write(output.get(), replacement.data(), replacement.size());
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0)
            return io(file.path, "write temporary sibling", written == 0 ? EIO : errno);
        replacement = replacement.drop_front(static_cast<std::size_t>(written));
    }
    if (::fchmod(output.get(), file.identity.st_mode & 07777) != 0)
        return io(file.path, "set permissions");
    if (::fsync(output.get()) != 0)
        return io(file.path, "flush temporary sibling");
    if (output.close() != 0)
        return io(file.path, "close temporary sibling");

    auto current = readFile(file.path);
    if (!current) {
        llvm::consumeError(current.takeError());
        return concurrent(file.path);
    }
    if (!unchanged(file.identity, current->identity) || file.text != current->text)
        return concurrent(file.path);
    struct stat visible{};
    if (::lstat(file.path.c_str(), &visible) != 0 || !unchanged(file.identity, visible))
        return concurrent(file.path);
    if (::rename(temp.name.c_str(), file.path.c_str()) != 0)
        return io(file.path, "replace source");
    temp.name.clear();
    return llvm::Error::success();
}
} // namespace wsl
