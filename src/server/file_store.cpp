#include "server/file_store.h"

#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <stdexcept>
#include <system_error>

namespace dockbase::server {
namespace {

void check_id(std::string_view id) {
    if (id.size() != 32 || id.find_first_not_of("0123456789abcdef") != std::string_view::npos)
        throw std::invalid_argument("Invalid opaque file ID");
}

void sync_fd(int fd, const char *operation) {
    while (::fsync(fd) != 0) {
        if (errno == EINTR)
            continue;
        throw std::system_error(errno, std::generic_category(), operation);
    }
}

} // namespace

FileStore::FileStore(const std::filesystem::path &directory) {
    if (directory.empty())
        throw std::invalid_argument("File storage directory cannot be empty");
    std::filesystem::create_directories(directory);
    const auto path = std::filesystem::absolute(directory).lexically_normal();
    directory_fd_ = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (directory_fd_ < 0)
        throw std::system_error(errno, std::generic_category(), "Open file storage directory");
    if (::fchmod(directory_fd_, 0700) != 0) {
        const int code = errno;
        ::close(directory_fd_);
        directory_fd_ = -1;
        throw std::system_error(code, std::generic_category(), "Restrict file storage directory");
    }
}

FileStore::~FileStore() {
    if (directory_fd_ >= 0)
        ::close(directory_fd_);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
void FileStore::write(std::string_view id, std::string_view contents) {
    check_id(id);
    const std::string name(id);
    const std::string temporary = ".tmp-" + name + "-" + std::to_string(::getpid());
    const int fd = ::openat(directory_fd_, temporary.c_str(),
                            O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        throw std::system_error(errno, std::generic_category(), "Create stored file");
    bool descriptor_open = true;
    bool temporary_exists = true;
    bool published = false;
    try {
        std::size_t written = 0;
        while (written < contents.size()) {
            const auto count = ::write(fd, contents.data() + written, contents.size() - written);
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0)
                throw std::system_error(count < 0 ? errno : EIO, std::generic_category(),
                                        "Write stored file");
            written += static_cast<std::size_t>(count);
        }
        sync_fd(fd, "Sync stored file");
        if (::close(fd) != 0) {
            descriptor_open = false;
            throw std::system_error(errno, std::generic_category(), "Close stored file");
        }
        descriptor_open = false;
        if (::linkat(directory_fd_, temporary.c_str(), directory_fd_, name.c_str(), 0) != 0)
            throw std::system_error(errno, std::generic_category(), "Publish stored file");
        published = true;
        if (::unlinkat(directory_fd_, temporary.c_str(), 0) != 0)
            throw std::system_error(errno, std::generic_category(), "Remove temporary stored file");
        temporary_exists = false;
        sync_fd(directory_fd_, "Sync file storage directory");
    } catch (...) {
        bool cleanup_failed = false;
        if (descriptor_open)
            cleanup_failed = (::close(fd) != 0) || cleanup_failed;
        if (temporary_exists && ::unlinkat(directory_fd_, temporary.c_str(), 0) != 0 &&
            errno != ENOENT)
            cleanup_failed = true;
        if (published && ::unlinkat(directory_fd_, name.c_str(), 0) != 0 && errno != ENOENT)
            cleanup_failed = true;
        try {
            sync_fd(directory_fd_, "Sync file storage cleanup");
        } catch (...) {
            // Preserve the original failure and report uncertain cleanup.
            cleanup_failed = true;
        }
        cleanup_pending_ = cleanup_pending_ || cleanup_failed;
        throw;
    }
}

std::string FileStore::read(std::string_view id, std::size_t maximum_bytes) const {
    check_id(id);
    const std::string name(id);
    const int fd = ::openat(directory_fd_, name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        throw std::system_error(errno, std::generic_category(), "Open stored file");
    struct stat status{};
    const int stat_result = ::fstat(fd, &status);
    if (stat_result != 0 || !S_ISREG(status.st_mode) || status.st_size < 0 ||
        static_cast<std::uintmax_t>(status.st_size) > maximum_bytes) {
        const int code = stat_result != 0 ? errno : EFBIG;
        ::close(fd);
        throw std::system_error(code, std::generic_category(), "Validate stored file");
    }
    std::string contents(static_cast<std::size_t>(status.st_size), '\0');
    std::size_t read_bytes = 0;
    while (read_bytes < contents.size()) {
        const auto count = ::read(fd, contents.data() + read_bytes, contents.size() - read_bytes);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0) {
            const int code = count < 0 ? errno : EIO;
            ::close(fd);
            throw std::system_error(code, std::generic_category(), "Read stored file");
        }
        read_bytes += static_cast<std::size_t>(count);
    }
    if (::close(fd) != 0)
        throw std::system_error(errno, std::generic_category(), "Close stored file");
    return contents;
}

void FileStore::remove(std::string_view id) {
    check_id(id);
    const std::string name(id);
    if (::unlinkat(directory_fd_, name.c_str(), 0) != 0 && errno != ENOENT)
        throw std::system_error(errno, std::generic_category(), "Remove stored file");
    sync_fd(directory_fd_, "Sync file storage directory");
}

bool FileStore::cleanup_pending() const noexcept { return cleanup_pending_; }

} // namespace dockbase::server
