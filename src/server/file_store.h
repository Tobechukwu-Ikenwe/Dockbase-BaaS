#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>

namespace dockbase::server {

class FileStore {
  public:
    explicit FileStore(const std::filesystem::path &directory);
    ~FileStore();
    FileStore(const FileStore &) = delete;
    FileStore &operator=(const FileStore &) = delete;

    void write(std::string_view id, std::string_view contents);
    [[nodiscard]] std::string read(std::string_view id, std::size_t maximum_bytes) const;
    void remove(std::string_view id);
    [[nodiscard]] bool cleanup_pending() const noexcept;

  private:
    int directory_fd_ = -1;
    bool cleanup_pending_ = false;
};

} // namespace dockbase::server
