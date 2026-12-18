#pragma once

#include "dockbase/sqlite_store.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace dockbase::server {

class FileStore;

struct ApiError {
    int http_status;
    std::string code;
    std::string message;
};

template <class T> using ServiceResult = std::variant<T, ApiError>;

struct AuthReply {
    std::string user_id;
    std::string access_token;
};

struct UserProfile {
    std::string id;
    std::string email;
    bool is_admin = false;
};

struct StoredRecord {
    std::string id;
    std::string collection;
    std::string document_json;
};

struct StoredFileMetadata {
    std::string id;
    std::string filename;
    std::string content_type;
    std::size_t size = 0;
};

struct StoredFile {
    StoredFileMetadata metadata;
    std::string contents;
};

class RecordService {
  public:
    static std::unique_ptr<RecordService> open(const std::filesystem::path &database_path,
                                               const std::filesystem::path &file_storage_path = {},
                                               std::size_t max_file_bytes = 1024 * 1024);
    ~RecordService();
    RecordService(const RecordService &) = delete;
    RecordService &operator=(const RecordService &) = delete;

    [[nodiscard]] ServiceResult<AuthReply> register_user(std::string_view email,
                                                         std::string_view password);
    [[nodiscard]] ServiceResult<AuthReply> login(std::string_view email, std::string_view password);
    [[nodiscard]] std::optional<std::string> authenticate(std::string_view bearer_token);
    [[nodiscard]] bool logout(std::string_view bearer_token);
    [[nodiscard]] ServiceResult<AuthReply> renew_session(std::string_view bearer_token);
    [[nodiscard]] ServiceResult<AuthReply> change_password(std::string_view bearer_token,
                                                           std::string_view current_password,
                                                           std::string_view new_password);
    [[nodiscard]] ServiceResult<UserProfile> profile(std::string_view owner_id) const;
    [[nodiscard]] ServiceResult<bool> bootstrap_admin(std::string_view email,
                                                      std::string_view password);
    [[nodiscard]] ServiceResult<UserProfile> create_user(std::string_view admin_id,
                                                         std::string_view email,
                                                         std::string_view password);
    [[nodiscard]] ServiceResult<std::vector<UserProfile>> list_users(std::string_view admin_id) const;
    [[nodiscard]] ServiceResult<bool> delete_user(std::string_view admin_id,
                                                  std::string_view user_id);
    [[nodiscard]] ServiceResult<dockbase::CollectionRow> create_collection(
        std::string_view admin_id, std::string_view name, std::string_view fields_json,
        std::string_view read_rule = "owner");
    [[nodiscard]] ServiceResult<std::vector<dockbase::CollectionRow>> list_collections(
        std::string_view admin_id) const;
    [[nodiscard]] ServiceResult<dockbase::CollectionRow> update_collection(
        std::string_view admin_id, std::string_view name, std::string_view fields_json,
        std::string_view read_rule = "owner");
    [[nodiscard]] std::optional<std::string> collection_read_rule(std::string_view name) const;
    [[nodiscard]] ServiceResult<bool> delete_collection(std::string_view admin_id,
                                                        std::string_view name);

    [[nodiscard]] ServiceResult<StoredRecord> create_record(std::string_view owner_id,
                                                            std::string_view collection,
                                                            std::string document_json);
    [[nodiscard]] ServiceResult<std::vector<StoredRecord>> list_records(std::string_view owner_id,
                                                                        std::string_view collection,
                                                                        std::size_t limit,
                                                                        std::size_t offset,
                                                                        dockbase::RecordSort sort =
                                                                            dockbase::RecordSort::CreatedAscending,
                                                                        const std::optional<dockbase::RecordFilter> &filter =
                                                                            std::nullopt) const;
    [[nodiscard]] ServiceResult<std::size_t> count_records(std::string_view owner_id,
                                                           std::string_view collection,
                                                           const std::optional<dockbase::RecordFilter> &filter =
                                                               std::nullopt) const;
    [[nodiscard]] ServiceResult<StoredRecord> get_record(std::string_view owner_id,
                                                         std::string_view collection,
                                                         std::string_view record_id) const;
    [[nodiscard]] ServiceResult<StoredRecord> replace_record(std::string_view owner_id,
                                                             std::string_view collection,
                                                             std::string_view record_id,
                                                             std::string document_json);
    [[nodiscard]] ServiceResult<bool> delete_record(std::string_view owner_id,
                                                    std::string_view collection,
                                                    std::string_view record_id);

    [[nodiscard]] ServiceResult<StoredFileMetadata> upload_file(std::string_view owner_id,
                                                                std::string filename,
                                                                std::string content_type,
                                                                std::string_view contents);
    [[nodiscard]] ServiceResult<StoredFile> read_file(std::string_view owner_id,
                                                      std::string_view file_id) const;
    [[nodiscard]] ServiceResult<bool> delete_file(std::string_view owner_id,
                                                  std::string_view file_id);

    [[nodiscard]] bool healthy() const noexcept;
    [[nodiscard]] bool file_cleanup_pending() const noexcept;
    [[nodiscard]] const std::filesystem::path &database_path() const noexcept;

  private:
    RecordService(std::unique_ptr<dockbase::SqliteStore> store, std::filesystem::path path,
                  int lock_fd, std::filesystem::path file_storage_path, std::size_t max_file_bytes);
    [[nodiscard]] ServiceResult<AuthReply> issue_session(std::string_view owner_id);
    [[nodiscard]] bool ready() const noexcept;

    std::unique_ptr<dockbase::SqliteStore> store_;
    std::filesystem::path database_path_;
    int lock_fd_ = -1;
    std::filesystem::path file_storage_path_;
    std::size_t max_file_bytes_ = 0;
    std::unique_ptr<FileStore> file_store_;
    mutable std::mutex mutex_;
    std::atomic_bool healthy_{true};
    bool file_cleanup_pending_ = false;
};

} // namespace dockbase::server
