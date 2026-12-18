#include "server/service.h"

#include "server/crypto.h"
#include "server/file_store.h"
#include "server/schema.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace dockbase::server {
namespace {

constexpr std::size_t kMaxDocumentBytes = std::size_t{64} * 1024U;
constexpr std::size_t kMaxListLimit = 100;
constexpr std::size_t kMaxActiveSessions = 10000;
constexpr auto kSessionLifetime = std::chrono::hours(12);

ApiError error(int status, std::string code, std::string message) {
    return {status, std::move(code), std::move(message)};
}

std::string normalize_email(std::string_view email) {
    if (email.empty() || email.size() > 254)
        return {};
    const auto at = email.find('@');
    if (at == std::string_view::npos || at == 0 || at + 1 >= email.size() ||
        email.find('@', at + 1) != std::string_view::npos ||
        email.find('.', at + 1) == std::string_view::npos)
        return {};
    std::string normalized;
    normalized.reserve(email.size());
    for (const auto ch : email) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte <= 0x20 || byte >= 0x7f)
            return {};
        normalized.push_back(static_cast<char>(std::tolower(byte)));
    }
    return normalized;
}

bool valid_password(std::string_view password) {
    return password.size() >= 12 && password.size() <= 128 &&
           std::none_of(password.begin(), password.end(),
                        [](char value) { return value == '\0' || value == '\r' || value == '\n'; });
}

bool valid_collection(std::string_view collection) {
    return !collection.empty() && collection.size() <= 64 &&
           std::all_of(collection.begin(), collection.end(), [](char value) {
               const auto byte = static_cast<unsigned char>(value);
               return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
                      (byte >= '0' && byte <= '9') || value == '_' || value == '-';
           });
}

bool valid_filename(std::string_view filename) {
    if (filename.empty() || filename.size() > 255 || filename == "." || filename == ".." ||
        filename.front() == ' ' || filename.back() == ' ')
        return false;
    return std::all_of(filename.begin(), filename.end(), [](char value) {
        const auto byte = static_cast<unsigned char>(value);
        return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
               (byte >= '0' && byte <= '9') || value == '_' || value == '-' || value == '.' ||
               value == ' ';
    });
}

bool valid_content_type(std::string_view content_type) {
    if (content_type.empty() || content_type.size() > 127)
        return false;
    const auto slash = content_type.find('/');
    if (slash == std::string_view::npos || slash == 0 || slash + 1 == content_type.size() ||
        content_type.find('/', slash + 1) != std::string_view::npos)
        return false;
    return std::all_of(content_type.begin(), content_type.end(), [](char value) {
        const auto byte = static_cast<unsigned char>(value);
        return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
               (byte >= '0' && byte <= '9') || value == '/' || value == '!' || value == '#' ||
               value == '$' || value == '&' || value == '^' || value == '_' || value == '.' ||
               value == '+' || value == '-';
    });
}

bool valid_file_id(std::string_view id) {
    return id.size() == 32 && id.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

int open_database_lock(const std::filesystem::path &path) {
    auto lock_path = path;
    lock_path += ".lock";
    const int fd = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        throw std::system_error(errno, std::generic_category(), "Open database lock");
    struct stat status{};
    const int stat_result = ::fstat(fd, &status);
    if (stat_result != 0 || !S_ISREG(status.st_mode)) {
        const int code = stat_result != 0 ? errno : EINVAL;
        ::close(fd);
        throw std::system_error(code, std::generic_category(),
                                "Database lock must be a regular file");
    }
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        const int code = errno;
        ::close(fd);
        if (code == EWOULDBLOCK || code == EAGAIN)
            throw std::runtime_error("Database is already open by another process");
        throw std::system_error(code, std::generic_category(), "Lock database");
    }
    return fd;
}

std::int64_t now_milliseconds() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

StoredRecord convert_record(dockbase::RecordRow row) {
    return {std::move(row.id), std::move(row.collection), std::move(row.document_json)};
}

StoredFileMetadata convert_file(dockbase::FileRow row) {
    return {std::move(row.id), std::move(row.filename), std::move(row.content_type), row.size};
}

} // namespace

RecordService::RecordService(std::unique_ptr<dockbase::SqliteStore> store,
                             std::filesystem::path path, int lock_fd,
                             std::filesystem::path file_storage_path, std::size_t max_file_bytes)
    : store_(std::move(store)), database_path_(std::move(path)), lock_fd_(lock_fd),
      file_storage_path_(std::move(file_storage_path)), max_file_bytes_(max_file_bytes),
      file_store_(std::make_unique<FileStore>(file_storage_path_)) {}

RecordService::~RecordService() {
    if (lock_fd_ >= 0)
        ::close(lock_fd_);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
std::unique_ptr<RecordService> RecordService::open(const std::filesystem::path &database_path,
                                                   const std::filesystem::path &file_storage_path,
                                                   std::size_t max_file_bytes) {
    if (database_path.empty())
        throw std::invalid_argument("Database path cannot be empty");
    if (max_file_bytes == 0 || max_file_bytes > std::size_t{16} * 1024U * 1024U)
        throw std::invalid_argument("Invalid file storage path or maximum file size");
    auto absolute = std::filesystem::absolute(database_path).lexically_normal();
    const auto parent = absolute.parent_path();
    if (!parent.empty())
        std::filesystem::create_directories(parent);
    if (std::filesystem::is_symlink(std::filesystem::symlink_status(absolute)))
        throw std::runtime_error("Database path must not be a symbolic link");
    const int lock_fd = open_database_lock(absolute);
    try {
        auto store = std::make_unique<dockbase::SqliteStore>(absolute);
        auto effective_file_storage_path = file_storage_path;
        if (effective_file_storage_path.empty())
            effective_file_storage_path = parent / "files";
        return std::unique_ptr<RecordService>(new RecordService(
            std::move(store), std::move(absolute), lock_fd,
            std::filesystem::absolute(effective_file_storage_path).lexically_normal(),
            max_file_bytes));
    } catch (...) {
        ::close(lock_fd);
        throw;
    }
}

bool RecordService::ready() const noexcept {
    return healthy_.load(std::memory_order_acquire) && store_ != nullptr;
}
bool RecordService::healthy() const noexcept { return ready(); }
bool RecordService::file_cleanup_pending() const noexcept {
    std::lock_guard lock(mutex_);
    return file_cleanup_pending_ || (file_store_ && file_store_->cleanup_pending());
}
const std::filesystem::path &RecordService::database_path() const noexcept {
    return database_path_;
}

ServiceResult<AuthReply> RecordService::issue_session(std::string_view owner_id) {
    const auto token = "dockbase_" + crypto::random_hex(32);
    const auto now = std::chrono::system_clock::now();
    const auto expiry = now + kSessionLifetime;
    const auto expiry_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(expiry.time_since_epoch()).count();
    if (!store_->insert_session(crypto::token_digest(token), owner_id, expiry_ms,
                                now_milliseconds(), kMaxActiveSessions))
        return error(429, "too_many_sessions", "Session capacity is temporarily full");
    return AuthReply{std::string(owner_id), token};
}

ServiceResult<AuthReply> RecordService::register_user(std::string_view email,
                                                      std::string_view password) {
    std::lock_guard lock(mutex_);
    if (!ready())
        return error(503, "storage_unavailable", "Database storage is unavailable");
    const auto normalized = normalize_email(email);
    if (normalized.empty() || !valid_password(password))
        return error(400, "invalid_credentials",
                     "Provide a valid email and a password of 12 to 128 bytes");
    try {
        if (store_->user_exists(normalized))
            return error(409, "account_exists", "An account with that email already exists");
        const auto user_id = crypto::random_hex(16);
        const auto salt = crypto::random_hex(16);
        store_->insert_user({user_id, normalized, salt, crypto::password_verifier(password, salt)},
                            now_milliseconds());
        return issue_session(user_id);
    } catch (const std::bad_alloc &) {
        return error(503, "resource_exhausted", "Server ran out of memory");
    } catch (...) {
        return error(500, "internal_error", "Could not create account");
    }
}

ServiceResult<AuthReply> RecordService::login(std::string_view email, std::string_view password) {
    std::lock_guard lock(mutex_);
    if (!ready())
        return error(503, "storage_unavailable", "Database storage is unavailable");
    try {
        const auto normalized = normalize_email(email);
        const auto user = normalized.empty() ? std::nullopt : store_->find_user(normalized);
        if (user && valid_password(password) &&
            crypto::verify_password(password, user->salt, user->verifier))
            return issue_session(user->id);
        constexpr std::string_view dummy_salt = "00112233445566778899aabbccddeeff";
        if (!user && valid_password(password))
            (void)crypto::password_verifier(password, dummy_salt);
        return error(401, "invalid_credentials", "Email or password is incorrect");
    } catch (const std::bad_alloc &) {
        return error(503, "resource_exhausted", "Server ran out of memory");
    } catch (...) {
        return error(500, "internal_error", "Could not authenticate account");
    }
}

std::optional<std::string> RecordService::authenticate(std::string_view bearer_token) {
    std::lock_guard lock(mutex_);
    constexpr std::string_view token_prefix = "dockbase_";
    if (!ready() || bearer_token.size() != token_prefix.size() + 64 ||
        bearer_token.substr(0, token_prefix.size()) != token_prefix)
        return std::nullopt;
    try {
        return store_->find_session_owner(crypto::token_digest(bearer_token), now_milliseconds());
    } catch (...) {
        healthy_ = false;
        return std::nullopt;
    }
}

bool RecordService::logout(std::string_view bearer_token) {
    std::lock_guard lock(mutex_);
    constexpr std::string_view token_prefix = "dockbase_";
    if (!ready() || bearer_token.size() != token_prefix.size() + 64 ||
        bearer_token.substr(0, token_prefix.size()) != token_prefix)
        return false;
    try {
        return store_->delete_session(crypto::token_digest(bearer_token));
    } catch (...) {
        healthy_ = false;
        return false;
    }
}

ServiceResult<AuthReply> RecordService::renew_session(std::string_view bearer_token) {
    std::lock_guard lock(mutex_);
    constexpr std::string_view token_prefix = "dockbase_";
    if (!ready())
        return error(503, "storage_unavailable", "Database storage is unavailable");
    if (bearer_token.size() != token_prefix.size() + 64 ||
        bearer_token.substr(0, token_prefix.size()) != token_prefix)
        return error(401, "unauthenticated", "Bearer token is invalid or expired");
    try {
        const auto replacement = "dockbase_" + crypto::random_hex(32);
        const auto now = now_milliseconds();
        const auto expiry = now +
            std::chrono::duration_cast<std::chrono::milliseconds>(kSessionLifetime).count();
        auto owner = store_->rotate_session(crypto::token_digest(bearer_token),
                                            crypto::token_digest(replacement), now, expiry);
        if (!owner)
            return error(401, "unauthenticated", "Bearer token is invalid or expired");
        return AuthReply{std::move(*owner), replacement};
    } catch (const std::bad_alloc &) {
        return error(503, "resource_exhausted", "Server ran out of memory");
    } catch (...) {
        return error(500, "internal_error", "Could not renew session");
    }
}

ServiceResult<AuthReply> RecordService::change_password(std::string_view bearer_token,
                                                        std::string_view current_password,
                                                        std::string_view new_password) {
    std::lock_guard lock(mutex_);
    constexpr std::string_view token_prefix = "dockbase_";
    if (!ready())
        return error(503, "storage_unavailable", "Database storage is unavailable");
    if (bearer_token.size() != token_prefix.size() + 64 ||
        bearer_token.substr(0, token_prefix.size()) != token_prefix)
        return error(401, "unauthenticated", "Bearer token is invalid or expired");
    if (!valid_password(new_password))
        return error(400, "invalid_password", "New password must be 12 to 128 bytes");
    try {
        auto owner = store_->find_session_owner(crypto::token_digest(bearer_token),
                                                 now_milliseconds());
        if (!owner)
            return error(401, "unauthenticated", "Bearer token is invalid or expired");
        auto user = store_->find_user_by_id(*owner);
        if (!user || !valid_password(current_password) ||
            !crypto::verify_password(current_password, user->salt, user->verifier))
            return error(401, "invalid_credentials", "Current password is incorrect");
        if (new_password == current_password)
            return error(400, "invalid_password", "New password must differ");
        const auto salt = crypto::random_hex(16);
        const auto replacement = "dockbase_" + crypto::random_hex(32);
        const auto now = now_milliseconds();
        const auto expiry = now +
            std::chrono::duration_cast<std::chrono::milliseconds>(kSessionLifetime).count();
        if (!store_->replace_password_and_sessions(
                *owner, salt, crypto::password_verifier(new_password, salt),
                crypto::token_digest(replacement), now, expiry))
            return error(404, "not_found", "Account not found");
        return AuthReply{std::move(*owner), replacement};
    } catch (const std::bad_alloc &) {
        return error(503, "resource_exhausted", "Server ran out of memory");
    } catch (...) {
        return error(500, "internal_error", "Could not change password");
    }
}

ServiceResult<UserProfile> RecordService::profile(std::string_view owner_id) const {
    std::lock_guard lock(mutex_);
    if (!ready())
        return error(503, "storage_unavailable", "Database storage is unavailable");
    if (owner_id.empty())
        return error(401, "unauthenticated", "An authenticated owner is required");
    try {
        auto user = store_->find_user_by_id(owner_id);
        if (!user)
            return error(404, "not_found", "Account not found");
        return UserProfile{std::string(owner_id), std::move(user->email), user->is_admin};
    } catch (const std::bad_alloc &) {
        return error(503, "resource_exhausted", "Server ran out of memory");
    } catch (...) {
        return error(500, "internal_error", "Could not read account");
    }
}

ServiceResult<bool> RecordService::bootstrap_admin(std::string_view email,
                                                    std::string_view password) {
    std::lock_guard lock(mutex_);
    if (!ready())
        return error(503, "storage_unavailable", "Database storage is unavailable");
    const auto normalized = normalize_email(email);
    if (normalized.empty() || !valid_password(password))
        return error(400, "invalid_credentials", "Valid email and 12 to 128 byte password required");
    try {
        if (store_->has_admin() || store_->user_exists(normalized))
            return error(409, "bootstrap_unavailable", "Admin already exists or email is in use");
        const auto salt = crypto::random_hex(16);
        store_->insert_user({crypto::random_hex(16), normalized, salt,
                             crypto::password_verifier(password, salt), true}, now_milliseconds());
        return true;
    } catch (...) {
        return error(500, "internal_error", "Could not bootstrap admin");
    }
}

ServiceResult<UserProfile> RecordService::create_user(std::string_view admin_id,
                                                       std::string_view email,
                                                       std::string_view password) {
    std::lock_guard lock(mutex_);
    if (!ready())
        return error(503, "storage_unavailable", "Database storage is unavailable");
    try {
        const auto admin = store_->find_user_by_id(admin_id);
        if (!admin || !admin->is_admin)
            return error(403, "forbidden", "Admin access required");
        const auto normalized = normalize_email(email);
        if (normalized.empty() || !valid_password(password))
            return error(400, "invalid_credentials", "Valid email and 12 to 128 byte password required");
        if (store_->user_exists(normalized))
            return error(409, "account_exists", "An account with that email already exists");
        const auto id = crypto::random_hex(16);
        const auto salt = crypto::random_hex(16);
        store_->insert_user({id, normalized, salt, crypto::password_verifier(password, salt), false},
                            now_milliseconds());
        return UserProfile{id, normalized, false};
    } catch (...) {
        return error(500, "internal_error", "Could not create user");
    }
}

ServiceResult<std::vector<UserProfile>> RecordService::list_users(std::string_view admin_id) const {
    std::lock_guard lock(mutex_);
    if (!ready())
        return error(503, "storage_unavailable", "Database storage is unavailable");
    try {
        const auto admin = store_->find_user_by_id(admin_id);
        if (!admin || !admin->is_admin)
            return error(403, "forbidden", "Admin access required");
        std::vector<UserProfile> profiles;
        for (auto &user : store_->list_users())
            profiles.push_back({std::move(user.id), std::move(user.email), user.is_admin});
        return profiles;
    } catch (...) {
        return error(500, "internal_error", "Could not list users");
    }
}

ServiceResult<bool> RecordService::delete_user(std::string_view admin_id,
                                                std::string_view user_id) {
    std::lock_guard lock(mutex_);
    if (!ready())
        return error(503, "storage_unavailable", "Database storage is unavailable");
    try {
        const auto admin = store_->find_user_by_id(admin_id);
        if (!admin || !admin->is_admin)
            return error(403, "forbidden", "Admin access required");
        if (!store_->delete_user(user_id))
            return error(409, "user_not_empty", "User is absent, an admin, or still owns data");
        return true;
    } catch (...) {
        return error(500, "internal_error", "Could not delete user");
    }
}

ServiceResult<dockbase::CollectionRow> RecordService::create_collection(
    std::string_view admin_id, std::string_view name, std::string_view fields_json,
    std::string_view read_rule) {
    std::lock_guard lock(mutex_);
    if (!ready())
        return error(503, "storage_unavailable", "Database storage is unavailable");
    if (!valid_collection(name))
        return error(400, "invalid_collection", "Collection name is invalid");
    if (read_rule != "owner" && read_rule != "authenticated" && read_rule != "public")
        return error(400, "invalid_read_rule", "Read rule must be owner, authenticated, or public");
    if (auto failure = validate_field_definitions(fields_json))
        return error(400, "invalid_schema", std::move(*failure));
    try {
        const auto admin = store_->find_user_by_id(admin_id);
        if (!admin || !admin->is_admin)
            return error(403, "forbidden", "Admin access required");
        if (store_->find_collection(name))
            return error(409, "collection_exists", "Collection already exists");
        store_->create_collection(name, fields_json, now_milliseconds(), read_rule);
        return dockbase::CollectionRow{std::string(name), std::string(fields_json), true,
                                       std::string(read_rule)};
    } catch (...) {
        return error(500, "internal_error", "Could not create collection");
    }
}

ServiceResult<std::vector<dockbase::CollectionRow>> RecordService::list_collections(
    std::string_view admin_id) const {
    std::lock_guard lock(mutex_);
    if (!ready())
        return error(503, "storage_unavailable", "Database storage is unavailable");
    try {
        const auto admin = store_->find_user_by_id(admin_id);
        if (!admin || !admin->is_admin)
            return error(403, "forbidden", "Admin access required");
        return store_->list_collections();
    } catch (...) {
        return error(500, "internal_error", "Could not list collections");
    }
}

ServiceResult<dockbase::CollectionRow> RecordService::update_collection(
    std::string_view admin_id, std::string_view name, std::string_view fields_json,
    std::string_view read_rule) {
    std::lock_guard lock(mutex_);
    if (!ready())
        return error(503, "storage_unavailable", "Database storage is unavailable");
    if (read_rule != "owner" && read_rule != "authenticated" && read_rule != "public")
        return error(400, "invalid_read_rule", "Read rule must be owner, authenticated, or public");
    if (auto failure = validate_field_definitions(fields_json))
        return error(400, "invalid_schema", std::move(*failure));
    try {
        const auto admin = store_->find_user_by_id(admin_id);
        if (!admin || !admin->is_admin)
            return error(403, "forbidden", "Admin access required");
        if (!store_->find_collection(name))
            return error(404, "not_found", "Collection not found");
        if (!store_->update_collection(name, fields_json, now_milliseconds(), read_rule))
            return error(409, "collection_not_empty", "Schema can only change on an empty collection");
        return dockbase::CollectionRow{std::string(name), std::string(fields_json), true,
                                       std::string(read_rule)};
    } catch (...) {
        return error(500, "internal_error", "Could not update collection");
    }
}

std::optional<std::string> RecordService::collection_read_rule(std::string_view name) const {
    std::lock_guard lock(mutex_);
    if (!ready())
        return std::nullopt;
    try {
        auto collection = store_->find_collection(name);
        return collection ? std::optional<std::string>(collection->read_rule) : std::nullopt;
    } catch (...) {
        return std::nullopt;
    }
}

ServiceResult<bool> RecordService::delete_collection(std::string_view admin_id,
                                                      std::string_view name) {
    std::lock_guard lock(mutex_);
    if (!ready())
        return error(503, "storage_unavailable", "Database storage is unavailable");
    try {
        const auto admin = store_->find_user_by_id(admin_id);
        if (!admin || !admin->is_admin)
            return error(403, "forbidden", "Admin access required");
        if (!store_->find_collection(name))
            return error(404, "not_found", "Collection not found");
        if (!store_->delete_empty_collection(name))
            return error(409, "collection_not_empty", "Collection must be empty before deletion");
        return true;
    } catch (...) {
        return error(500, "internal_error", "Could not delete collection");
    }
}

ServiceResult<StoredRecord> RecordService::create_record(std::string_view owner_id,
                                                         std::string_view collection,
                                                         std::string document_json) {
    std::lock_guard lock(mutex_);
    if (!ready())
        return error(503, "storage_unavailable", "Database storage is unavailable");
    if (owner_id.empty())
        return error(401, "unauthenticated", "An authenticated owner is required");
    if (!valid_collection(collection) || document_json.empty() ||
        document_json.size() > kMaxDocumentBytes)
        return error(400, "invalid_record", "Invalid collection name or record size");
    try {
        auto definition = store_->find_collection(collection);
        if (!definition && store_->has_admin())
            return error(404, "collection_not_found", "Collection must be created by an admin");
        if (definition && definition->strict_schema) {
            if (auto failure = validate_record_fields(definition->fields_json, document_json)) {
                if (failure->starts_with("Stored collection schema"))
                    return error(500, "schema_unavailable", "Collection schema is invalid");
                return error(400, "invalid_record", std::move(*failure));
            }
        }
        return convert_record(store_->insert_record(crypto::random_hex(16), owner_id, collection,
                                                    std::move(document_json), now_milliseconds()));
    } catch (const std::bad_alloc &) {
        return error(503, "resource_exhausted", "Server ran out of memory");
    } catch (...) {
        return error(500, "internal_error", "Could not create record");
    }
}

ServiceResult<std::vector<StoredRecord>> RecordService::list_records(std::string_view owner_id,
                                                                     std::string_view collection,
                                                                     std::size_t limit,
                                                                     std::size_t offset,
                                                                     dockbase::RecordSort sort,
                                                                     const std::optional<dockbase::RecordFilter> &filter) const {
    std::lock_guard lock(mutex_);
    if (!ready())
        return error(503, "storage_unavailable", "Database storage is unavailable");
    if (!valid_collection(collection) || limit == 0 || limit > kMaxListLimit || offset > 1000000)
        return error(400, "invalid_pagination", "Invalid collection, limit, or offset");
    try {
        if (filter) {
            auto definition = store_->find_collection(collection);
            if (!definition || !definition->strict_schema)
                return error(400, "invalid_filter", "Filtering requires a strict collection schema");
            if (auto failure = validate_record_filter(definition->fields_json,
                                                      filter->field, filter->value_json)) {
                if (failure->starts_with("Stored collection schema"))
                    return error(500, "schema_unavailable", "Collection schema is invalid");
                return error(400, "invalid_filter", std::move(*failure));
            }
        }
        const auto user = owner_id.empty() ? std::nullopt : store_->find_user_by_id(owner_id);
        auto stored = store_->list_records(user && user->is_admin ? std::string_view{} : owner_id,
                                           collection, limit, offset, sort, filter);
        std::vector<StoredRecord> output;
        output.reserve(stored.size());
        for (auto &row : stored)
            output.push_back(convert_record(std::move(row)));
        return output;
    } catch (const std::bad_alloc &) {
        return error(503, "resource_exhausted", "Server ran out of memory");
    } catch (...) {
        return error(500, "internal_error", "Could not list records");
    }
}

ServiceResult<std::size_t> RecordService::count_records(std::string_view owner_id,
                                                        std::string_view collection,
                                                        const std::optional<dockbase::RecordFilter> &filter) const {
    std::lock_guard lock(mutex_);
    if (!ready())
        return error(503, "storage_unavailable", "Database storage is unavailable");
    if (!valid_collection(collection))
        return error(400, "invalid_collection", "Invalid collection name");
    try {
        if (filter) {
            auto definition = store_->find_collection(collection);
            if (!definition || !definition->strict_schema)
                return error(400, "invalid_filter", "Filtering requires a strict collection schema");
            if (auto failure = validate_record_filter(definition->fields_json,
                                                      filter->field, filter->value_json)) {
                if (failure->starts_with("Stored collection schema"))
                    return error(500, "schema_unavailable", "Collection schema is invalid");
                return error(400, "invalid_filter", std::move(*failure));
            }
        }
        const auto user = owner_id.empty() ? std::nullopt : store_->find_user_by_id(owner_id);
        return store_->count_records(user && user->is_admin ? std::string_view{} : owner_id,
                                     collection, filter);
    } catch (const std::bad_alloc &) {
        return error(503, "resource_exhausted", "Server ran out of memory");
    } catch (...) {
        return error(500, "internal_error", "Could not count records");
    }
}

ServiceResult<StoredRecord> RecordService::get_record(std::string_view owner_id,
                                                      std::string_view collection,
                                                      std::string_view record_id) const {
    std::lock_guard lock(mutex_);
    if (!ready())
        return error(503, "storage_unavailable", "Database storage is unavailable");
    if (!valid_collection(collection) || record_id.size() != 32)
        return error(400, "invalid_record_id", "Invalid collection name or record ID");
    try {
        const auto user = owner_id.empty() ? std::nullopt : store_->find_user_by_id(owner_id);
        auto row = store_->find_record(user && user->is_admin ? std::string_view{} : owner_id,
                                       collection, record_id);
        if (!row)
            return error(404, "not_found", "Record not found");
        return convert_record(std::move(*row));
    } catch (const std::bad_alloc &) {
        return error(503, "resource_exhausted", "Server ran out of memory");
    } catch (...) {
        return error(500, "internal_error", "Could not read record");
    }
}

ServiceResult<StoredRecord> RecordService::replace_record(std::string_view owner_id,
                                                          std::string_view collection,
                                                          std::string_view record_id,
                                                          std::string document_json) {
    std::lock_guard lock(mutex_);
    if (!ready())
        return error(503, "storage_unavailable", "Database storage is unavailable");
    if (owner_id.empty())
        return error(401, "unauthenticated", "An authenticated owner is required");
    if (!valid_collection(collection) || record_id.size() != 32 || document_json.empty() ||
        document_json.size() > kMaxDocumentBytes)
        return error(400, "invalid_record", "Invalid collection, record ID, or record size");
    try {
        if (auto definition = store_->find_collection(collection);
            definition && definition->strict_schema) {
            if (auto failure = validate_record_fields(definition->fields_json, document_json)) {
                if (failure->starts_with("Stored collection schema"))
                    return error(500, "schema_unavailable", "Collection schema is invalid");
                return error(400, "invalid_record", std::move(*failure));
            }
        }
        const auto user = store_->find_user_by_id(owner_id);
        auto row = store_->update_record(user && user->is_admin ? std::string_view{} : owner_id,
                                        collection, record_id, std::move(document_json),
                                         now_milliseconds());
        if (!row)
            return error(404, "not_found", "Record not found");
        return convert_record(std::move(*row));
    } catch (const std::bad_alloc &) {
        return error(503, "resource_exhausted", "Server ran out of memory");
    } catch (...) {
        return error(500, "internal_error", "Could not update record");
    }
}

ServiceResult<bool> RecordService::delete_record(std::string_view owner_id,
                                                 std::string_view collection,
                                                 std::string_view record_id) {
    std::lock_guard lock(mutex_);
    if (!ready())
        return error(503, "storage_unavailable", "Database storage is unavailable");
    if (owner_id.empty())
        return error(401, "unauthenticated", "An authenticated owner is required");
    if (!valid_collection(collection) || record_id.size() != 32)
        return error(400, "invalid_record_id", "Invalid collection name or record ID");
    try {
        const auto user = store_->find_user_by_id(owner_id);
        if (!store_->delete_record(user && user->is_admin ? std::string_view{} : owner_id,
                                   collection, record_id))
            return error(404, "not_found", "Record not found");
        return true;
    } catch (...) {
        return error(500, "internal_error", "Could not delete record");
    }
}

ServiceResult<StoredFileMetadata> RecordService::upload_file(std::string_view owner_id,
                                                             std::string filename,
                                                             std::string content_type,
                                                             std::string_view contents) {
    std::lock_guard lock(mutex_);
    if (!ready())
        return error(503, "storage_unavailable", "Database storage is unavailable");
    if (owner_id.empty())
        return error(401, "unauthenticated", "An authenticated owner is required");
    if (!valid_filename(filename) || !valid_content_type(content_type) ||
        contents.size() > max_file_bytes_)
        return error(400, "invalid_file", "Invalid file name, content type, or file size");
    const auto id = crypto::random_hex(16);
    try {
        const auto digest = crypto::sha256_hex(contents);
        file_store_->write(id, contents);
        try {
            store_->insert_file(id, owner_id, filename, content_type, contents.size(), digest,
                                now_milliseconds());
        } catch (...) {
            try {
                file_store_->remove(id);
            } catch (...) {
                file_cleanup_pending_ = true;
            }
            throw;
        }
        return StoredFileMetadata{id, std::move(filename), std::move(content_type),
                                  contents.size()};
    } catch (const std::bad_alloc &) {
        return error(503, "resource_exhausted", "Server ran out of memory");
    } catch (...) {
        return error(500, "file_storage_error", "Could not store file");
    }
}

ServiceResult<StoredFile> RecordService::read_file(std::string_view owner_id,
                                                   std::string_view file_id) const {
    std::lock_guard lock(mutex_);
    if (!ready())
        return error(503, "storage_unavailable", "Database storage is unavailable");
    if (!valid_file_id(file_id))
        return error(400, "invalid_file_id", "Invalid file ID");
    try {
        auto row = store_->find_file(owner_id, file_id);
        if (!row)
            return error(404, "not_found", "File not found");
        auto contents = file_store_->read(file_id, max_file_bytes_);
        if (contents.size() != row->size || crypto::sha256_hex(contents) != row->sha256)
            return error(500, "file_integrity_error", "Stored file failed integrity checks");
        return StoredFile{convert_file(std::move(*row)), std::move(contents)};
    } catch (const std::bad_alloc &) {
        return error(503, "resource_exhausted", "Server ran out of memory");
    } catch (...) {
        return error(500, "file_storage_error", "Could not read file");
    }
}

ServiceResult<bool> RecordService::delete_file(std::string_view owner_id,
                                               std::string_view file_id) {
    std::lock_guard lock(mutex_);
    if (!ready())
        return error(503, "storage_unavailable", "Database storage is unavailable");
    if (owner_id.empty())
        return error(401, "unauthenticated", "An authenticated owner is required");
    if (!valid_file_id(file_id))
        return error(400, "invalid_file_id", "Invalid file ID");
    try {
        if (!store_->delete_file(owner_id, file_id))
            return error(404, "not_found", "File not found");
        try {
            file_store_->remove(file_id);
        } catch (...) {
            file_cleanup_pending_ = true;
        }
        return true;
    } catch (...) {
        return error(500, "file_storage_error", "Could not delete file");
    }
}

} // namespace dockbase::server
