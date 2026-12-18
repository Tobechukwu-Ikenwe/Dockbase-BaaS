#include "dockbase/sqlite_store.h"

#include <sqlite3.h>

#include <gtest/gtest.h>

#include <filesystem>
#include <stdexcept>
#include <string>
#include <unistd.h>

namespace {

class SqliteStoreTests : public testing::Test {
  protected:
    void SetUp() override {
        directory = std::filesystem::temp_directory_path() /
                    ("dockbase-sqlite-store-" + std::to_string(::getpid()));
        std::filesystem::remove_all(directory);
        std::filesystem::create_directories(directory);
        path = directory / "nested" / "dockbase.sqlite";
        store = std::make_unique<dockbase::SqliteStore>(path);
    }

    void TearDown() override {
        store.reset();
        std::filesystem::remove_all(directory);
    }

    std::filesystem::path directory;
    std::filesystem::path path;
    std::unique_ptr<dockbase::SqliteStore> store;
};

TEST_F(SqliteStoreTests, InitializesSchemaAndPersistsUsersAndSessionsAcrossReopen) {
    const dockbase::UserRow user{"u1", "person@example.test", "salt", "verifier"};
    store->insert_user(user, 100);
    ASSERT_TRUE(store->user_exists(user.email));
    EXPECT_EQ(store->find_user(user.email)->id, "u1");
    EXPECT_EQ(store->find_user_email("u1"), user.email);
    EXPECT_FALSE(store->find_user_email("unknown"));
    ASSERT_TRUE(store->insert_session("digest", "u1", 500, 100, 10));
    EXPECT_EQ(store->find_session_owner("digest", 101), "u1");

    store.reset();
    store = std::make_unique<dockbase::SqliteStore>(path);
    ASSERT_TRUE(store->find_user(user.email));
    EXPECT_EQ(store->find_session_owner("digest", 101), "u1");
    EXPECT_TRUE(store->delete_session("digest"));
    EXPECT_FALSE(store->find_session_owner("digest", 101));
}

TEST_F(SqliteStoreTests, RotationRejectsExpiredSessionsWithoutChangingThem) {
    store->insert_user({"u1", "person@example.test", "salt", "verifier"}, 1);
    ASSERT_TRUE(store->insert_session("expired", "u1", 100, 1, 10));
    EXPECT_FALSE(store->rotate_session("expired", "replacement", 100, 200));
    EXPECT_FALSE(store->find_session_owner("replacement", 101));
    ASSERT_TRUE(store->insert_session("live", "u1", 200, 100, 10));
    EXPECT_EQ(store->rotate_session("live", "next", 101, 300), "u1");
    EXPECT_FALSE(store->find_session_owner("live", 102));
    EXPECT_EQ(store->find_session_owner("next", 102), "u1");
}

TEST_F(SqliteStoreTests, PasswordChangeAtomicallyRevokesSessions) {
    store->insert_user({"u1", "person@example.test", "salt", "verifier"}, 1);
    ASSERT_TRUE(store->insert_session("first", "u1", 500, 1, 10));
    ASSERT_TRUE(store->insert_session("second", "u1", 500, 1, 10));
    sqlite3 *connection = nullptr;
    ASSERT_EQ(sqlite3_open(path.c_str(), &connection), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(connection,
        "CREATE TRIGGER reject_new_session BEFORE INSERT ON _dockbase_sessions "
        "BEGIN SELECT RAISE(ABORT, 'injected failure'); END;",
        nullptr, nullptr, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(connection), SQLITE_OK);
    EXPECT_THROW((void)store->replace_password_and_sessions(
        "u1", "new-salt", "new-verifier", "replacement", 100, 600), std::runtime_error);
    EXPECT_EQ(store->find_user_by_id("u1")->verifier, "verifier");
    EXPECT_EQ(store->find_session_owner("first", 100), "u1");
    EXPECT_EQ(store->find_session_owner("second", 100), "u1");
    ASSERT_EQ(sqlite3_open(path.c_str(), &connection), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(connection, "DROP TRIGGER reject_new_session", nullptr,
                           nullptr, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(connection), SQLITE_OK);
    ASSERT_TRUE(store->replace_password_and_sessions(
        "u1", "new-salt", "new-verifier", "replacement", 100, 600));
    EXPECT_EQ(store->find_user_by_id("u1")->verifier, "new-verifier");
    EXPECT_FALSE(store->find_session_owner("first", 101));
    EXPECT_FALSE(store->find_session_owner("second", 101));
    EXPECT_EQ(store->find_session_owner("replacement", 101), "u1");
}

TEST_F(SqliteStoreTests, EnforcesOwnerScopedRecordOperationsAndOrdering) {
    store->insert_user({"alice", "alice@example.test", "s", "v"}, 1);
    store->insert_user({"bob", "bob@example.test", "s", "v"}, 1);
    const auto first = store->insert_record("r1", "alice", "notes", R"({"n":1})", 2);
    (void)store->insert_record("r2", "alice", "notes", R"({"n":2})", 3);
    (void)store->insert_record("r3", "bob", "notes", R"({"n":3})", 4);

    EXPECT_EQ(store->list_records("alice", "notes", 10, 0).size(), 2U);
    EXPECT_EQ(store->list_records("bob", "notes", 10, 0).size(), 1U);
    EXPECT_EQ(store->count_records("alice", "notes"), 2U);
    EXPECT_EQ(store->count_records("bob", "notes"), 1U);
    EXPECT_EQ(store->count_records("", "notes"), 3U);
    auto newest = store->list_records("alice", "notes", 1, 0,
                                      dockbase::RecordSort::CreatedDescending);
    ASSERT_EQ(newest.size(), 1U);
    EXPECT_EQ(newest.front().id, "r2");
    auto oldest = store->list_records("alice", "notes", 1, 0);
    ASSERT_EQ(oldest.size(), 1U);
    EXPECT_EQ(oldest.front().id, "r1");
    EXPECT_FALSE(store->find_record("bob", "notes", first.id));
    EXPECT_FALSE(store->update_record("bob", "notes", first.id, "{}", 4));
    EXPECT_FALSE(store->delete_record("bob", "notes", first.id));

    auto updated = store->update_record("alice", "notes", first.id, R"({"n":7})", 4);
    ASSERT_TRUE(updated);
    EXPECT_EQ(updated->document_json, R"({"n":7})");
    EXPECT_TRUE(store->delete_record("alice", "notes", "r2"));
}

TEST_F(SqliteStoreTests, PersistsExplicitStrictCollectionDefinitions) {
    constexpr auto fields = R"([{"name":"title","type":"text","required":true}])";
    store->create_collection("articles", fields, 7);
    auto collection = store->find_collection("articles");
    ASSERT_TRUE(collection);
    EXPECT_TRUE(collection->strict_schema);
    EXPECT_EQ(collection->fields_json, fields);
    EXPECT_THROW(store->create_collection("articles", fields, 8), std::runtime_error);
    store.reset();
    store = std::make_unique<dockbase::SqliteStore>(path);
    collection = store->find_collection("articles");
    ASSERT_TRUE(collection);
    EXPECT_TRUE(collection->strict_schema);
    EXPECT_EQ(collection->fields_json, fields);
}

TEST_F(SqliteStoreTests, FiltersRecordsWithBoundJsonValuesAndOwnerScope) {
    store->insert_user({"alice", "alice@example.test", "s", "v"}, 1);
    store->insert_user({"bob", "bob@example.test", "s", "v"}, 1);
    store->create_collection("articles",
        R"([{"name":"title","type":"text","required":true},{"name":"count","type":"integer","required":false}])", 1);
    (void)store->insert_record("a1", "alice", "articles", R"({"title":"hello","count":3})", 2);
    (void)store->insert_record("a2", "alice", "articles", R"({"title":"other","count":null})", 3);
    (void)store->insert_record("b1", "bob", "articles", R"({"title":"hello","count":3})", 4);
    const dockbase::RecordFilter filter{"title", R"("hello")"};
    EXPECT_EQ(store->count_records("alice", "articles", filter), 1U);
    EXPECT_EQ(store->count_records("bob", "articles", filter), 1U);
    EXPECT_EQ(store->count_records("", "articles", filter), 2U);
    auto alice = store->list_records("alice", "articles", 10, 0,
                                      dockbase::RecordSort::CreatedAscending, filter);
    ASSERT_EQ(alice.size(), 1U);
    EXPECT_EQ(alice.front().id, "a1");
    EXPECT_EQ(store->count_records("alice", "articles", dockbase::RecordFilter{"count", "3"}),
              1U);
    EXPECT_EQ(store->count_records("alice", "articles", dockbase::RecordFilter{"count", "null"}),
              1U);
    EXPECT_EQ(store->count_records("bob", "articles", dockbase::RecordFilter{"count", "null"}),
              0U);
}

TEST_F(SqliteStoreTests, UpgradesVersionOneCollectionWithoutChangingLegacyMode) {
    const auto legacy_path = directory / "legacy.sqlite";
    sqlite3 *connection = nullptr;
    ASSERT_EQ(sqlite3_open(legacy_path.c_str(), &connection), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(connection,
        "CREATE TABLE _dockbase_migrations (version INTEGER PRIMARY KEY, applied_at_ms INTEGER NOT NULL);"
        "INSERT INTO _dockbase_migrations VALUES(1,1);"
        "CREATE TABLE _dockbase_users (id TEXT PRIMARY KEY, email TEXT, password_salt TEXT,"
        "password_verifier TEXT, created_at_ms INTEGER);"
        "CREATE TABLE _dockbase_collections (id TEXT PRIMARY KEY, name TEXT NOT NULL UNIQUE,"
        "type TEXT NOT NULL DEFAULT 'base', fields_json TEXT NOT NULL DEFAULT '[]',"
        "list_rule TEXT, view_rule TEXT, create_rule TEXT, update_rule TEXT, delete_rule TEXT,"
        "created_at_ms INTEGER NOT NULL, updated_at_ms INTEGER NOT NULL);"
        "INSERT INTO _dockbase_collections(id,name,created_at_ms,updated_at_ms)"
        "VALUES('notes','notes',1,1);",
        nullptr, nullptr, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_close(connection), SQLITE_OK);
    dockbase::SqliteStore migrated(legacy_path);
    auto collection = migrated.find_collection("notes");
    ASSERT_TRUE(collection);
    EXPECT_FALSE(collection->strict_schema);
    EXPECT_EQ(collection->fields_json, "[]");
}

TEST_F(SqliteStoreTests, RollsBackRecordInsertWhenDatabaseRejectsStatement) {
    store->insert_user({"u1", "u@example.test", "s", "v"}, 1);
    sqlite3 *connection = nullptr;
    ASSERT_EQ(sqlite3_open(path.c_str(), &connection), SQLITE_OK);
    char *message = nullptr;
    const int result =
        sqlite3_exec(connection,
                     "CREATE TRIGGER reject_record BEFORE INSERT ON _dockbase_records "
                     "BEGIN SELECT RAISE(ABORT, 'injected failure'); END;",
                     nullptr, nullptr, &message);
    if (message)
        sqlite3_free(message);
    ASSERT_EQ(result, SQLITE_OK);
    ASSERT_EQ(sqlite3_close(connection), SQLITE_OK);

    EXPECT_THROW((void)store->insert_record("r1", "u1", "notes", "{}", 2), std::runtime_error);
    EXPECT_TRUE(store->list_records("u1", "notes", 10, 0).empty());
}

TEST_F(SqliteStoreTests, EnforcesForeignKeysAndFileMetadataOwnerScope) {
    EXPECT_THROW((void)store->insert_session("d", "missing", 100, 1, 10), std::runtime_error);
    store->insert_user({"u1", "u@example.test", "s", "v"}, 1);
    store->insert_file("f1", "u1", "a.txt", "text/plain", 3, "hash", 2);
    ASSERT_TRUE(store->find_file("u1", "f1"));
    EXPECT_FALSE(store->find_file("other", "f1"));
    EXPECT_TRUE(store->delete_file("u1", "f1"));
}

} // namespace
