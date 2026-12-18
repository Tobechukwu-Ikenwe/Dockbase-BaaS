#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct sqlite3;

namespace dockbase {

struct UserRow {
    std::string id;
    std::string email;
    std::string salt;
    std::string verifier;
    bool is_admin = false;
};

struct RecordRow {
    std::string id;
    std::string collection;
    std::string document_json;
};

struct CollectionRow {
    std::string name;
    std::string fields_json;
    bool strict_schema = false;
    std::string read_rule = "owner";
};

enum class RecordSort { CreatedAscending, CreatedDescending };

struct RecordFilter {
    std::string field;
    std::string value_json;
};

struct FileRow {
    std::string id;
    std::string filename;
    std::string content_type;
    std::size_t size = 0;
    std::string sha256;
};

/** SQLite-backed Dockbase system and record storage. */
class SqliteStore {
  public:
    explicit SqliteStore(const std::filesystem::path &path);
    ~SqliteStore();
    SqliteStore(const SqliteStore &) = delete;
    SqliteStore &operator=(const SqliteStore &) = delete;

    [[nodiscard]] const std::filesystem::path &path() const noexcept { return path_; }

    [[nodiscard]] bool user_exists(std::string_view email) const;
    void insert_user(const UserRow &user, std::int64_t now_ms);
    [[nodiscard]] std::optional<UserRow> find_user(std::string_view email) const;
    [[nodiscard]] std::optional<UserRow> find_user_by_id(std::string_view id) const;
    [[nodiscard]] std::optional<std::string> find_user_email(std::string_view id) const;
    [[nodiscard]] bool has_admin() const;
    [[nodiscard]] std::vector<UserRow> list_users() const;
    [[nodiscard]] bool delete_user(std::string_view id);

    [[nodiscard]] bool insert_session(std::string_view digest, std::string_view owner_id,
                                      std::int64_t expires_at_ms, std::int64_t now_ms,
                                      std::size_t maximum_active);
    [[nodiscard]] std::optional<std::string> find_session_owner(std::string_view digest,
                                                                std::int64_t now_ms) const;
    [[nodiscard]] bool delete_session(std::string_view digest);
    [[nodiscard]] std::optional<std::string>
    rotate_session(std::string_view old_digest, std::string_view new_digest,
                   std::int64_t now_ms, std::int64_t expires_at_ms);
    [[nodiscard]] bool replace_password_and_sessions(std::string_view owner_id,
                                                      std::string_view salt,
                                                      std::string_view verifier,
                                                      std::string_view new_digest,
                                                      std::int64_t now_ms,
                                                      std::int64_t expires_at_ms);

    void ensure_collection(std::string_view name, std::int64_t now_ms);
    void create_collection(std::string_view name, std::string_view fields_json,
                           std::int64_t now_ms, std::string_view read_rule = "owner");
    [[nodiscard]] std::optional<CollectionRow> find_collection(std::string_view name) const;
    [[nodiscard]] std::vector<CollectionRow> list_collections() const;
    [[nodiscard]] bool update_collection(std::string_view name, std::string_view fields_json,
                                         std::int64_t now_ms, std::string_view read_rule = "owner");
    [[nodiscard]] bool delete_empty_collection(std::string_view name);
    [[nodiscard]] RecordRow insert_record(std::string id, std::string_view owner_id,
                                          std::string_view collection, std::string document_json,
                                          std::int64_t now_ms);
    [[nodiscard]] std::vector<RecordRow> list_records(std::string_view owner_id,
                                                      std::string_view collection,
                                                      std::size_t limit, std::size_t offset,
                                                      RecordSort sort = RecordSort::CreatedAscending,
                                                      const std::optional<RecordFilter> &filter =
                                                          std::nullopt) const;
    [[nodiscard]] std::size_t count_records(std::string_view owner_id,
                                            std::string_view collection,
                                            const std::optional<RecordFilter> &filter =
                                                std::nullopt) const;
    [[nodiscard]] std::optional<RecordRow>
    find_record(std::string_view owner_id, std::string_view collection, std::string_view id) const;
    [[nodiscard]] std::optional<RecordRow>
    update_record(std::string_view owner_id, std::string_view collection, std::string_view id,
                  std::string document_json, std::int64_t now_ms);
    [[nodiscard]] bool delete_record(std::string_view owner_id, std::string_view collection,
                                     std::string_view id);

    void insert_file(std::string_view id, std::string_view owner_id, std::string_view filename,
                     std::string_view content_type, std::size_t size, std::string_view sha256,
                     std::int64_t now_ms);
    [[nodiscard]] std::optional<FileRow> find_file(std::string_view owner_id,
                                                   std::string_view id) const;
    [[nodiscard]] bool delete_file(std::string_view owner_id, std::string_view id);

  private:
    void migrate();

    std::filesystem::path path_;
    sqlite3 *db_ = nullptr;
};

} // namespace dockbase
