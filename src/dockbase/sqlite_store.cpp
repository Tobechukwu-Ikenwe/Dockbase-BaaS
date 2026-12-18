#include "dockbase/sqlite_store.h"

#include <sqlite3.h>

#include <chrono>
#include <limits>
#include <stdexcept>
#include <utility>

namespace dockbase {
namespace {

[[noreturn]] void fail(sqlite3 *db, std::string_view operation, int result = SQLITE_ERROR) {
    throw std::runtime_error(std::string(operation) + " (sqlite " + std::to_string(result) +
                             "): " + sqlite3_errmsg(db));
}

void exec(sqlite3 *db, const char *sql) {
    char *message = nullptr;
    const int result = sqlite3_exec(db, sql, nullptr, nullptr, &message);
    if (result == SQLITE_OK)
        return;
    std::string detail = message ? message : sqlite3_errmsg(db);
    sqlite3_free(message);
    throw std::runtime_error("SQLite statement failed (sqlite " + std::to_string(result) +
                             "): " + detail);
}

std::int64_t checked_i64(std::size_t value) {
    if (value > static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max()))
        throw std::length_error("SQLite integer value exceeds signed 64-bit range");
    return static_cast<std::int64_t>(value);
}

class Statement {
  public:
    Statement(sqlite3 *db, const char *sql) : db_(db) {
        const int result =
            sqlite3_prepare_v3(db, sql, -1, SQLITE_PREPARE_PERSISTENT, &statement_, nullptr);
        if (result != SQLITE_OK)
            fail(db_, "Prepare SQLite statement", result);
    }

    ~Statement() { sqlite3_finalize(statement_); }
    Statement(const Statement &) = delete;
    Statement &operator=(const Statement &) = delete;

    void bind_text(int index, std::string_view value) {
        const auto *data = value.empty() ? "" : value.data();
        const int result =
            sqlite3_bind_text64(statement_, index, data, static_cast<sqlite3_uint64>(value.size()),
                                SQLITE_TRANSIENT, SQLITE_UTF8);
        if (result != SQLITE_OK)
            fail(db_, "Bind SQLite text", result);
    }

    void bind_i64(int index, std::int64_t value) {
        const int result = sqlite3_bind_int64(statement_, index, value);
        if (result != SQLITE_OK)
            fail(db_, "Bind SQLite integer", result);
    }

    [[nodiscard]] bool step() {
        const int result = sqlite3_step(statement_);
        if (result == SQLITE_ROW)
            return true;
        if (result == SQLITE_DONE)
            return false;
        fail(db_, "Execute SQLite statement", result);
    }

    [[nodiscard]] std::string text(int column) const {
        const auto *value = sqlite3_column_text(statement_, column);
        const int length = sqlite3_column_bytes(statement_, column);
        if (!value || length < 0)
            return {};
        return {reinterpret_cast<const char *>(value), static_cast<std::size_t>(length)};
    }

    [[nodiscard]] std::int64_t integer(int column) const {
        return sqlite3_column_int64(statement_, column);
    }

  private:
    sqlite3 *db_;
    sqlite3_stmt *statement_ = nullptr;
};

class Transaction {
  public:
    explicit Transaction(sqlite3 *db) : db_(db) { exec(db_, "BEGIN IMMEDIATE"); }
    ~Transaction() {
        if (!committed_)
            (void)sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    }
    Transaction(const Transaction &) = delete;
    Transaction &operator=(const Transaction &) = delete;
    void commit() {
        exec(db_, "COMMIT");
        committed_ = true;
    }

  private:
    sqlite3 *db_;
    bool committed_ = false;
};

std::string collection_id(sqlite3 *db, std::string_view name) {
    Statement query(db, "SELECT id FROM _dockbase_collections WHERE name = ?1");
    query.bind_text(1, name);
    if (!query.step())
        throw std::runtime_error("Dockbase collection does not exist");
    return query.text(0);
}

RecordRow read_record(Statement &query) { return {query.text(0), query.text(1), query.text(2)}; }

std::string record_scope_sql(bool owner_scoped, bool filtered) {
    std::string sql = " FROM _dockbase_records r "
                      "JOIN _dockbase_collections c ON c.id=r.collection_id "
                      "WHERE c.name=?1";
    if (owner_scoped)
        sql += " AND r.owner_id=?2";
    if (filtered) {
        const auto path_index = owner_scoped ? 3 : 2;
        const auto value_index = path_index + 1;
        const auto path = "?" + std::to_string(path_index);
        sql += " AND json_type(r.document_json," + path + ") IS NOT NULL";
        sql += " AND json_extract(r.document_json," + path + ") IS "
               "json_extract(?" + std::to_string(value_index) + ",'$')";
    }
    return sql;
}

int bind_record_scope(Statement &query, std::string_view owner_id,
                      std::string_view collection,
                      const std::optional<RecordFilter> &filter) {
    query.bind_text(1, collection);
    int next = 2;
    if (!owner_id.empty())
        query.bind_text(next++, owner_id);
    if (filter) {
        query.bind_text(next++, "$." + filter->field);
        query.bind_text(next++, filter->value_json);
    }
    return next;
}

} // namespace

SqliteStore::SqliteStore(const std::filesystem::path &path) : path_(path) {
    if (path.empty())
        throw std::invalid_argument("Dockbase database path cannot be empty");
    const auto parent = path.parent_path();
    if (!parent.empty())
        std::filesystem::create_directories(parent);
    const auto native_path = path.string();
    const int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX;
    const int result = sqlite3_open_v2(native_path.c_str(), &db_, flags, nullptr);
    if (result != SQLITE_OK) {
        const std::string detail = db_ ? sqlite3_errmsg(db_) : sqlite3_errstr(result);
        if (db_)
            sqlite3_close_v2(db_);
        db_ = nullptr;
        throw std::runtime_error("Could not open Dockbase SQLite database: " + detail);
    }
    try {
        sqlite3_extended_result_codes(db_, 1);
        if (sqlite3_busy_timeout(db_, 5000) != SQLITE_OK)
            fail(db_, "Configure SQLite busy timeout");
        exec(db_, "PRAGMA foreign_keys = ON");
        exec(db_, "PRAGMA journal_mode = WAL");
        exec(db_, "PRAGMA synchronous = FULL");
        exec(db_, "PRAGMA trusted_schema = OFF");
        exec(db_, "PRAGMA wal_autocheckpoint = 1000");
        migrate();
    } catch (...) {
        sqlite3_close_v2(db_);
        db_ = nullptr;
        throw;
    }
}

SqliteStore::~SqliteStore() {
    if (db_)
        sqlite3_close_v2(db_);
}

void SqliteStore::migrate() {
    exec(db_, "CREATE TABLE IF NOT EXISTS _dockbase_migrations ("
              "version INTEGER PRIMARY KEY, applied_at_ms INTEGER NOT NULL)");
    Statement current(db_, "SELECT COALESCE(MAX(version), 0) FROM _dockbase_migrations");
    if (!current.step())
        fail(db_, "Read Dockbase schema version");
    const auto version = current.integer(0);
    if (version > 3)
        throw std::runtime_error("Dockbase database schema is newer than this executable");
    if (version == 3)
        return;
    if (version == 0) {
    Transaction transaction(db_);
    exec(db_, "CREATE TABLE _dockbase_users ("
              "id TEXT PRIMARY KEY NOT NULL,"
              "email TEXT NOT NULL UNIQUE,"
              "password_salt TEXT NOT NULL,"
              "password_verifier TEXT NOT NULL,"
              "created_at_ms INTEGER NOT NULL)");
    exec(db_, "CREATE TABLE _dockbase_sessions ("
              "token_digest TEXT PRIMARY KEY NOT NULL,"
              "owner_id TEXT NOT NULL REFERENCES _dockbase_users(id) ON DELETE CASCADE,"
              "expires_at_ms INTEGER NOT NULL,"
              "created_at_ms INTEGER NOT NULL)");
    exec(db_, "CREATE INDEX _dockbase_sessions_expiry_idx "
              "ON _dockbase_sessions(expires_at_ms)");
    exec(db_,
         "CREATE TABLE _dockbase_collections ("
         "id TEXT PRIMARY KEY NOT NULL,"
         "name TEXT NOT NULL UNIQUE,"
         "type TEXT NOT NULL DEFAULT 'base' CHECK(type IN ('base','auth')),"
         "fields_json TEXT NOT NULL DEFAULT '[]',"
         "list_rule TEXT, view_rule TEXT, create_rule TEXT, update_rule TEXT, delete_rule TEXT,"
         "created_at_ms INTEGER NOT NULL, updated_at_ms INTEGER NOT NULL)");
    exec(db_, "CREATE TABLE _dockbase_records ("
              "id TEXT PRIMARY KEY NOT NULL,"
              "collection_id TEXT NOT NULL REFERENCES _dockbase_collections(id) ON DELETE CASCADE,"
              "owner_id TEXT NOT NULL REFERENCES _dockbase_users(id) ON DELETE CASCADE,"
              "document_json TEXT NOT NULL,"
              "created_at_ms INTEGER NOT NULL, updated_at_ms INTEGER NOT NULL)");
    exec(db_, "CREATE INDEX _dockbase_records_collection_idx "
              "ON _dockbase_records(collection_id, created_at_ms, id)");
    exec(db_, "CREATE INDEX _dockbase_records_owner_idx "
              "ON _dockbase_records(owner_id, collection_id, created_at_ms, id)");
    exec(db_, "CREATE TABLE _dockbase_files ("
              "id TEXT PRIMARY KEY NOT NULL,"
              "owner_id TEXT NOT NULL REFERENCES _dockbase_users(id) ON DELETE CASCADE,"
              "filename TEXT NOT NULL, content_type TEXT NOT NULL,"
              "byte_size INTEGER NOT NULL CHECK(byte_size >= 0),"
              "sha256 TEXT NOT NULL, created_at_ms INTEGER NOT NULL)");
    Statement applied(db_,
                      "INSERT INTO _dockbase_migrations(version, applied_at_ms) VALUES(1, ?1)");
    const auto applied_at = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count();
    applied.bind_i64(1, applied_at);
    (void)applied.step();
    transaction.commit();
    }
    if (version < 2) {
        Transaction schema_transaction(db_);
        exec(db_, "ALTER TABLE _dockbase_collections ADD COLUMN strict_schema INTEGER NOT NULL "
                  "DEFAULT 0 CHECK(strict_schema IN (0,1))");
        Statement applied_schema(db_,
                                 "INSERT INTO _dockbase_migrations(version, applied_at_ms) "
                                 "VALUES(2, ?1)");
        const auto applied_schema_at = std::chrono::duration_cast<std::chrono::milliseconds>(
                                           std::chrono::system_clock::now().time_since_epoch())
                                           .count();
        applied_schema.bind_i64(1, applied_schema_at);
        (void)applied_schema.step();
        schema_transaction.commit();
    }
    Transaction admin_transaction(db_);
    exec(db_, "ALTER TABLE _dockbase_users ADD COLUMN is_admin INTEGER NOT NULL DEFAULT 0 "
              "CHECK(is_admin IN (0,1))");
    Statement applied_admin(db_, "INSERT INTO _dockbase_migrations(version, applied_at_ms) "
                                 "VALUES(3, ?1)");
    const auto applied_admin_at = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::system_clock::now().time_since_epoch())
                                      .count();
    applied_admin.bind_i64(1, applied_admin_at);
    (void)applied_admin.step();
    admin_transaction.commit();
}

bool SqliteStore::user_exists(std::string_view email) const {
    Statement query(db_, "SELECT 1 FROM _dockbase_users WHERE email = ?1 LIMIT 1");
    query.bind_text(1, email);
    return query.step();
}

void SqliteStore::insert_user(const UserRow &user, std::int64_t now_ms) {
    Statement insert(db_, "INSERT INTO _dockbase_users "
                          "(id,email,password_salt,password_verifier,created_at_ms,is_admin) "
                          "VALUES(?1,?2,?3,?4,?5,?6)");
    insert.bind_text(1, user.id);
    insert.bind_text(2, user.email);
    insert.bind_text(3, user.salt);
    insert.bind_text(4, user.verifier);
    insert.bind_i64(5, now_ms);
    insert.bind_i64(6, user.is_admin ? 1 : 0);
    (void)insert.step();
}

std::optional<UserRow> SqliteStore::find_user(std::string_view email) const {
    Statement query(db_, "SELECT id,email,password_salt,password_verifier,is_admin "
                         "FROM _dockbase_users WHERE email = ?1");
    query.bind_text(1, email);
    if (!query.step())
        return std::nullopt;
    return UserRow{query.text(0), query.text(1), query.text(2), query.text(3), query.integer(4) == 1};
}

std::optional<UserRow> SqliteStore::find_user_by_id(std::string_view id) const {
    Statement query(db_, "SELECT id,email,password_salt,password_verifier,is_admin "
                         "FROM _dockbase_users WHERE id = ?1");
    query.bind_text(1, id);
    if (!query.step())
        return std::nullopt;
    return UserRow{query.text(0), query.text(1), query.text(2), query.text(3), query.integer(4) == 1};
}

std::optional<std::string> SqliteStore::find_user_email(std::string_view id) const {
    Statement query(db_, "SELECT email FROM _dockbase_users WHERE id = ?1");
    query.bind_text(1, id);
    if (!query.step())
        return std::nullopt;
    return query.text(0);
}

bool SqliteStore::has_admin() const {
    Statement query(db_, "SELECT 1 FROM _dockbase_users WHERE is_admin=1 LIMIT 1");
    return query.step();
}

std::vector<UserRow> SqliteStore::list_users() const {
    Statement query(db_, "SELECT id,email,password_salt,password_verifier,is_admin "
                         "FROM _dockbase_users ORDER BY email");
    std::vector<UserRow> users;
    while (query.step())
        users.push_back({query.text(0), query.text(1), query.text(2), query.text(3),
                         query.integer(4) == 1});
    return users;
}

bool SqliteStore::delete_user(std::string_view id) {
    Statement remove(db_, "DELETE FROM _dockbase_users WHERE id=?1 AND is_admin=0 "
                          "AND NOT EXISTS(SELECT 1 FROM _dockbase_records WHERE owner_id=?1) "
                          "AND NOT EXISTS(SELECT 1 FROM _dockbase_files WHERE owner_id=?1)");
    remove.bind_text(1, id);
    (void)remove.step();
    return sqlite3_changes(db_) == 1;
}

bool SqliteStore::insert_session(std::string_view digest, std::string_view owner_id,
                                 std::int64_t expires_at_ms, std::int64_t now_ms,
                                 std::size_t maximum_active) {
    Transaction transaction(db_);
    {
        Statement prune(db_, "DELETE FROM _dockbase_sessions WHERE expires_at_ms <= ?1");
        prune.bind_i64(1, now_ms);
        (void)prune.step();
    }
    {
        Statement count(db_, "SELECT COUNT(*) FROM _dockbase_sessions WHERE expires_at_ms > ?1");
        count.bind_i64(1, now_ms);
        if (!count.step())
            fail(db_, "Count active Dockbase sessions");
        if (count.integer(0) >= checked_i64(maximum_active))
            return false;
    }
    Statement insert(db_, "INSERT INTO _dockbase_sessions "
                          "(token_digest,owner_id,expires_at_ms,created_at_ms) "
                          "VALUES(?1,?2,?3,?4)");
    insert.bind_text(1, digest);
    insert.bind_text(2, owner_id);
    insert.bind_i64(3, expires_at_ms);
    insert.bind_i64(4, now_ms);
    (void)insert.step();
    transaction.commit();
    return true;
}

std::optional<std::string> SqliteStore::find_session_owner(std::string_view digest,
                                                           std::int64_t now_ms) const {
    Statement query(db_, "SELECT owner_id FROM _dockbase_sessions "
                         "WHERE token_digest = ?1 AND expires_at_ms > ?2");
    query.bind_text(1, digest);
    query.bind_i64(2, now_ms);
    if (!query.step())
        return std::nullopt;
    return query.text(0);
}

bool SqliteStore::delete_session(std::string_view digest) {
    Statement remove(db_, "DELETE FROM _dockbase_sessions WHERE token_digest = ?1");
    remove.bind_text(1, digest);
    (void)remove.step();
    return sqlite3_changes(db_) == 1;
}

std::optional<std::string> SqliteStore::rotate_session(std::string_view old_digest,
                                                       std::string_view new_digest,
                                                       std::int64_t now_ms,
                                                       std::int64_t expires_at_ms) {
    Transaction transaction(db_);
    Statement query(db_, "SELECT owner_id FROM _dockbase_sessions "
                         "WHERE token_digest=?1 AND expires_at_ms>?2");
    query.bind_text(1, old_digest);
    query.bind_i64(2, now_ms);
    if (!query.step())
        return std::nullopt;
    auto owner = query.text(0);
    Statement update(db_, "UPDATE _dockbase_sessions SET token_digest=?1, "
                          "expires_at_ms=?2, created_at_ms=?3 WHERE token_digest=?4");
    update.bind_text(1, new_digest);
    update.bind_i64(2, expires_at_ms);
    update.bind_i64(3, now_ms);
    update.bind_text(4, old_digest);
    (void)update.step();
    if (sqlite3_changes(db_) != 1)
        fail(db_, "Rotate Dockbase session");
    transaction.commit();
    return owner;
}

bool SqliteStore::replace_password_and_sessions(std::string_view owner_id,
                                                 std::string_view salt,
                                                 std::string_view verifier,
                                                 std::string_view new_digest,
                                                 std::int64_t now_ms,
                                                 std::int64_t expires_at_ms) {
    Transaction transaction(db_);
    Statement update(db_, "UPDATE _dockbase_users SET password_salt=?1, "
                          "password_verifier=?2 WHERE id=?3");
    update.bind_text(1, salt);
    update.bind_text(2, verifier);
    update.bind_text(3, owner_id);
    (void)update.step();
    if (sqlite3_changes(db_) != 1)
        return false;
    Statement revoke(db_, "DELETE FROM _dockbase_sessions WHERE owner_id=?1");
    revoke.bind_text(1, owner_id);
    (void)revoke.step();
    Statement issue(db_, "INSERT INTO _dockbase_sessions "
                         "(token_digest,owner_id,expires_at_ms,created_at_ms) "
                         "VALUES(?1,?2,?3,?4)");
    issue.bind_text(1, new_digest);
    issue.bind_text(2, owner_id);
    issue.bind_i64(3, expires_at_ms);
    issue.bind_i64(4, now_ms);
    (void)issue.step();
    transaction.commit();
    return true;
}

void SqliteStore::ensure_collection(std::string_view name, std::int64_t now_ms) {
    Statement insert(db_, "INSERT OR IGNORE INTO _dockbase_collections "
                          "(id,name,created_at_ms,updated_at_ms) VALUES(?1,?1,?2,?2)");
    insert.bind_text(1, name);
    insert.bind_i64(2, now_ms);
    (void)insert.step();
}

void SqliteStore::create_collection(std::string_view name, std::string_view fields_json,
                                    std::int64_t now_ms, std::string_view read_rule) {
    Statement insert(db_, "INSERT INTO _dockbase_collections "
                          "(id,name,fields_json,strict_schema,created_at_ms,updated_at_ms,"
                          "list_rule,view_rule) VALUES(?1,?2,?3,1,?4,?4,?5,?5)");
    insert.bind_text(1, name);
    insert.bind_text(2, name);
    insert.bind_text(3, fields_json);
    insert.bind_i64(4, now_ms);
    insert.bind_text(5, read_rule);
    (void)insert.step();
}

std::optional<CollectionRow> SqliteStore::find_collection(std::string_view name) const {
    Statement query(db_, "SELECT name,fields_json,strict_schema,COALESCE(list_rule,'owner') "
                         "FROM _dockbase_collections WHERE name=?1");
    query.bind_text(1, name);
    if (!query.step())
        return std::nullopt;
    return CollectionRow{query.text(0), query.text(1), query.integer(2) == 1, query.text(3)};
}

std::vector<CollectionRow> SqliteStore::list_collections() const {
    Statement query(db_, "SELECT name,fields_json,strict_schema,COALESCE(list_rule,'owner') "
                         "FROM _dockbase_collections "
                         "ORDER BY name");
    std::vector<CollectionRow> collections;
    while (query.step())
        collections.push_back({query.text(0), query.text(1), query.integer(2) == 1,
                               query.text(3)});
    return collections;
}

bool SqliteStore::update_collection(std::string_view name, std::string_view fields_json,
                                    std::int64_t now_ms, std::string_view read_rule) {
    // Existing records must be migrated explicitly; this endpoint only edits empty collections.
    Statement update(db_, "UPDATE _dockbase_collections SET fields_json=?1,strict_schema=1,"
                          "updated_at_ms=?2,list_rule=?4,view_rule=?4 WHERE name=?3 AND ("
                          "fields_json=?1 OR NOT EXISTS ("
                          "SELECT 1 FROM _dockbase_records WHERE collection_id="
                          "_dockbase_collections.id))");
    update.bind_text(1, fields_json);
    update.bind_i64(2, now_ms);
    update.bind_text(3, name);
    update.bind_text(4, read_rule);
    (void)update.step();
    return sqlite3_changes(db_) == 1;
}

bool SqliteStore::delete_empty_collection(std::string_view name) {
    Statement remove(db_, "DELETE FROM _dockbase_collections WHERE name=?1 AND NOT EXISTS ("
                          "SELECT 1 FROM _dockbase_records WHERE collection_id="
                          "_dockbase_collections.id)");
    remove.bind_text(1, name);
    (void)remove.step();
    return sqlite3_changes(db_) == 1;
}

RecordRow SqliteStore::insert_record(std::string id, std::string_view owner_id,
                                     std::string_view collection, std::string document_json,
                                     std::int64_t now_ms) {
    Transaction transaction(db_);
    ensure_collection(collection, now_ms);
    const auto collection_key = collection_id(db_, collection);
    Statement insert(db_, "INSERT INTO _dockbase_records "
                          "(id,collection_id,owner_id,document_json,created_at_ms,updated_at_ms) "
                          "VALUES(?1,?2,?3,?4,?5,?5)");
    insert.bind_text(1, id);
    insert.bind_text(2, collection_key);
    insert.bind_text(3, owner_id);
    insert.bind_text(4, document_json);
    insert.bind_i64(5, now_ms);
    (void)insert.step();
    transaction.commit();
    return {std::move(id), std::string(collection), std::move(document_json)};
}

std::vector<RecordRow> SqliteStore::list_records(std::string_view owner_id,
                                                 std::string_view collection, std::size_t limit,
                                                 std::size_t offset, RecordSort sort,
                                                 const std::optional<RecordFilter> &filter) const {
    std::string sql = "SELECT r.id,c.name,r.document_json" +
                      record_scope_sql(!owner_id.empty(), filter.has_value());
    sql += sort == RecordSort::CreatedDescending
               ? " ORDER BY r.created_at_ms DESC,r.id DESC"
               : " ORDER BY r.created_at_ms,r.id";
    const int limit_index = 2 + static_cast<int>(!owner_id.empty()) +
                            (filter ? 2 : 0);
    sql += " LIMIT ?" + std::to_string(limit_index) +
           " OFFSET ?" + std::to_string(limit_index + 1);
    Statement query(db_, sql.c_str());
    const int next = bind_record_scope(query, owner_id, collection, filter);
    query.bind_i64(next, checked_i64(limit));
    query.bind_i64(next + 1, checked_i64(offset));
    std::vector<RecordRow> rows;
    rows.reserve(limit);
    while (query.step())
        rows.push_back(read_record(query));
    return rows;
}

std::size_t SqliteStore::count_records(std::string_view owner_id,
                                        std::string_view collection,
                                        const std::optional<RecordFilter> &filter) const {
    const auto sql = "SELECT COUNT(*)" +
                     record_scope_sql(!owner_id.empty(), filter.has_value());
    Statement query(db_, sql.c_str());
    (void)bind_record_scope(query, owner_id, collection, filter);
    if (!query.step())
        fail(db_, "Count Dockbase records");
    const auto count = query.integer(0);
    if (count < 0 || static_cast<std::uint64_t>(count) >
                         std::numeric_limits<std::size_t>::max())
        throw std::runtime_error("Dockbase record count is out of range");
    return static_cast<std::size_t>(count);
}

std::optional<RecordRow> SqliteStore::find_record(std::string_view owner_id,
                                                  std::string_view collection,
                                                  std::string_view id) const {
    const char *sql = owner_id.empty()
                          ? "SELECT r.id,c.name,r.document_json FROM _dockbase_records r "
                            "JOIN _dockbase_collections c ON c.id=r.collection_id "
                            "WHERE c.name=?1 AND r.id=?2"
                          : "SELECT r.id,c.name,r.document_json FROM _dockbase_records r "
                            "JOIN _dockbase_collections c ON c.id=r.collection_id "
                            "WHERE c.name=?1 AND r.id=?2 AND r.owner_id=?3";
    Statement query(db_, sql);
    query.bind_text(1, collection);
    query.bind_text(2, id);
    if (!owner_id.empty())
        query.bind_text(3, owner_id);
    if (!query.step())
        return std::nullopt;
    return read_record(query);
}

std::optional<RecordRow> SqliteStore::update_record(std::string_view owner_id,
                                                    std::string_view collection,
                                                    std::string_view id, std::string document_json,
                                                    std::int64_t now_ms) {
    Transaction transaction(db_);
    Statement update(db_, "UPDATE _dockbase_records SET document_json=?1,updated_at_ms=?2 "
                          "WHERE id=?3 AND (?4='' OR owner_id=?4) AND collection_id=("
                          "SELECT id FROM _dockbase_collections WHERE name=?5)");
    update.bind_text(1, document_json);
    update.bind_i64(2, now_ms);
    update.bind_text(3, id);
    update.bind_text(4, owner_id);
    update.bind_text(5, collection);
    (void)update.step();
    if (sqlite3_changes(db_) != 1)
        return std::nullopt;
    transaction.commit();
    return RecordRow{std::string(id), std::string(collection), std::move(document_json)};
}

bool SqliteStore::delete_record(std::string_view owner_id, std::string_view collection,
                                std::string_view id) {
    Statement remove(db_, "DELETE FROM _dockbase_records WHERE id=?1 AND (?2='' OR owner_id=?2) "
                          "AND collection_id=(SELECT id FROM _dockbase_collections WHERE name=?3)");
    remove.bind_text(1, id);
    remove.bind_text(2, owner_id);
    remove.bind_text(3, collection);
    (void)remove.step();
    return sqlite3_changes(db_) == 1;
}

void SqliteStore::insert_file(std::string_view id, std::string_view owner_id,
                              std::string_view filename, std::string_view content_type,
                              std::size_t size, std::string_view sha256, std::int64_t now_ms) {
    Statement insert(db_, "INSERT INTO _dockbase_files "
                          "(id,owner_id,filename,content_type,byte_size,sha256,created_at_ms) "
                          "VALUES(?1,?2,?3,?4,?5,?6,?7)");
    insert.bind_text(1, id);
    insert.bind_text(2, owner_id);
    insert.bind_text(3, filename);
    insert.bind_text(4, content_type);
    insert.bind_i64(5, checked_i64(size));
    insert.bind_text(6, sha256);
    insert.bind_i64(7, now_ms);
    (void)insert.step();
}

std::optional<FileRow> SqliteStore::find_file(std::string_view owner_id,
                                              std::string_view id) const {
    Statement query(db_, "SELECT id,filename,content_type,byte_size,sha256 FROM _dockbase_files "
                         "WHERE id=?1 AND owner_id=?2");
    query.bind_text(1, id);
    query.bind_text(2, owner_id);
    if (!query.step())
        return std::nullopt;
    const auto size = query.integer(3);
    if (size < 0 || static_cast<std::uint64_t>(size) > std::numeric_limits<std::size_t>::max())
        throw std::runtime_error("Dockbase file metadata has an invalid size");
    return FileRow{query.text(0), query.text(1), query.text(2), static_cast<std::size_t>(size),
                   query.text(4)};
}

bool SqliteStore::delete_file(std::string_view owner_id, std::string_view id) {
    Statement remove(db_, "DELETE FROM _dockbase_files WHERE id=?1 AND owner_id=?2");
    remove.bind_text(1, id);
    remove.bind_text(2, owner_id);
    (void)remove.step();
    return sqlite3_changes(db_) == 1;
}

} // namespace dockbase
