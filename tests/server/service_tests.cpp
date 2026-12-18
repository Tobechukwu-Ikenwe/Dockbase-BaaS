#include "server/service.h"

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <unistd.h>

namespace {

class ServiceTests : public testing::Test {
  protected:
    void SetUp() override {
        directory = std::filesystem::temp_directory_path() /
                    ("dockbase-service-" + std::to_string(::getpid()));
        std::filesystem::remove_all(directory);
        std::filesystem::create_directories(directory);
        path = directory / "service.sqlite";
        service = dockbase::server::RecordService::open(path);
    }

    void TearDown() override {
        service.reset();
        std::filesystem::remove_all(directory);
    }

    dockbase::server::AuthReply register_user(std::string email) {
        auto result = service->register_user(email, "very-secure-password");
        EXPECT_TRUE(std::holds_alternative<dockbase::server::AuthReply>(result));
        return std::get<dockbase::server::AuthReply>(std::move(result));
    }

    std::filesystem::path directory;
    std::filesystem::path path;
    std::unique_ptr<dockbase::server::RecordService> service;
};

TEST_F(ServiceTests, RegistersAndAuthenticatesWithOpaqueExpiringSession) {
    const auto user = register_user("User@example.com");
    EXPECT_EQ(user.access_token.size(), 73U);
    EXPECT_TRUE(user.access_token.starts_with("dockbase_"));
    EXPECT_EQ(service->authenticate(user.access_token), user.user_id);
    auto profile = service->profile(user.user_id);
    ASSERT_TRUE(std::holds_alternative<dockbase::server::UserProfile>(profile));
    EXPECT_EQ(std::get<dockbase::server::UserProfile>(profile).email, "user@example.com");

    auto login = service->login("user@example.com", "very-secure-password");
    ASSERT_TRUE(std::holds_alternative<dockbase::server::AuthReply>(login));
    EXPECT_EQ(std::get<dockbase::server::AuthReply>(login).user_id, user.user_id);
    const auto login_token = std::get<dockbase::server::AuthReply>(login).access_token;
    EXPECT_TRUE(service->logout(login_token));
    EXPECT_FALSE(service->authenticate(login_token));
    EXPECT_FALSE(service->logout(login_token));
    EXPECT_FALSE(std::holds_alternative<dockbase::server::AuthReply>(
        service->login("user@example.com", "wrong-password")));
    EXPECT_FALSE(service->authenticate("dockbase_invalid"));
}

TEST_F(ServiceTests, ActiveSessionSurvivesRestartAndLogoutRevocationPersists) {
    const auto user = register_user("session-restart@example.com");
    service.reset();
    service = dockbase::server::RecordService::open(path);
    EXPECT_EQ(service->authenticate(user.access_token), user.user_id);

    ASSERT_TRUE(service->logout(user.access_token));
    service.reset();
    service = dockbase::server::RecordService::open(path);
    EXPECT_FALSE(service->authenticate(user.access_token));
}

TEST_F(ServiceTests, RenewRotatesSessionAndRevocationSurvivesRestart) {
    const auto user = register_user("renew@example.com");
    auto renewed = service->renew_session(user.access_token);
    ASSERT_TRUE(std::holds_alternative<dockbase::server::AuthReply>(renewed));
    const auto next = std::get<dockbase::server::AuthReply>(renewed);
    EXPECT_EQ(next.user_id, user.user_id);
    EXPECT_NE(next.access_token, user.access_token);
    EXPECT_FALSE(service->authenticate(user.access_token));
    EXPECT_EQ(service->authenticate(next.access_token), user.user_id);
    auto replay = service->renew_session(user.access_token);
    ASSERT_TRUE(std::holds_alternative<dockbase::server::ApiError>(replay));
    EXPECT_EQ(std::get<dockbase::server::ApiError>(replay).http_status, 401);
    service.reset();
    service = dockbase::server::RecordService::open(path);
    EXPECT_FALSE(service->authenticate(user.access_token));
    EXPECT_EQ(service->authenticate(next.access_token), user.user_id);
}

TEST_F(ServiceTests, PasswordChangeRevokesAllSessionsAndPersistsNewVerifier) {
    const auto user = register_user("password@example.com");
    auto another = service->login("password@example.com", "very-secure-password");
    ASSERT_TRUE(std::holds_alternative<dockbase::server::AuthReply>(another));
    const auto second_token = std::get<dockbase::server::AuthReply>(another).access_token;
    auto rejected = service->change_password(user.access_token, "incorrect-password",
                                              "a-new-secure-password");
    ASSERT_TRUE(std::holds_alternative<dockbase::server::ApiError>(rejected));
    EXPECT_EQ(std::get<dockbase::server::ApiError>(rejected).http_status, 401);
    EXPECT_EQ(service->authenticate(user.access_token), user.user_id);
    auto changed = service->change_password(user.access_token, "very-secure-password",
                                             "a-new-secure-password");
    ASSERT_TRUE(std::holds_alternative<dockbase::server::AuthReply>(changed));
    const auto replacement = std::get<dockbase::server::AuthReply>(changed).access_token;
    EXPECT_FALSE(service->authenticate(user.access_token));
    EXPECT_FALSE(service->authenticate(second_token));
    EXPECT_EQ(service->authenticate(replacement), user.user_id);
    service.reset();
    service = dockbase::server::RecordService::open(path);
    EXPECT_EQ(service->authenticate(replacement), user.user_id);
    auto old_login = service->login("password@example.com", "very-secure-password");
    ASSERT_TRUE(std::holds_alternative<dockbase::server::ApiError>(old_login));
    EXPECT_EQ(std::get<dockbase::server::ApiError>(old_login).http_status, 401);
    auto new_login = service->login("password@example.com", "a-new-secure-password");
    EXPECT_TRUE(std::holds_alternative<dockbase::server::AuthReply>(new_login));
}

TEST_F(ServiceTests, ReopeningExistingDatabasePreservesSessionsAndMigratesIdempotently) {
    const auto user = register_user("legacy-session@example.com");
    service.reset();
    service = dockbase::server::RecordService::open(path);
    EXPECT_EQ(service->authenticate(user.access_token), user.user_id);
}

TEST_F(ServiceTests, RejectsDuplicateAccountsAndInvalidCredentials) {
    (void)register_user("User@example.com");
    auto duplicate = service->register_user("USER@example.com", "very-secure-password");
    ASSERT_TRUE(std::holds_alternative<dockbase::server::ApiError>(duplicate));
    EXPECT_EQ(std::get<dockbase::server::ApiError>(duplicate).http_status, 409);
    auto weak_password = service->register_user("new@example.com", "short");
    ASSERT_TRUE(std::holds_alternative<dockbase::server::ApiError>(weak_password));
    EXPECT_EQ(std::get<dockbase::server::ApiError>(weak_password).http_status, 400);
}

TEST_F(ServiceTests, RecordCrudIsOwnerScopedAndPersistsAfterRestart) {
    const auto alice = register_user("alice@example.com");
    const auto bob = register_user("bob@example.com");
    auto created = service->create_record(alice.user_id, "notes", R"({"title":"private"})");
    ASSERT_TRUE(std::holds_alternative<dockbase::server::StoredRecord>(created));
    const auto record = std::get<dockbase::server::StoredRecord>(created);

    auto hidden = service->get_record(bob.user_id, "notes", record.id);
    ASSERT_TRUE(std::holds_alternative<dockbase::server::ApiError>(hidden));
    EXPECT_EQ(std::get<dockbase::server::ApiError>(hidden).http_status, 404);
    auto hidden_update =
        service->replace_record(bob.user_id, "notes", record.id, R"({"title":"takeover"})");
    ASSERT_TRUE(std::holds_alternative<dockbase::server::ApiError>(hidden_update));
    EXPECT_EQ(std::get<dockbase::server::ApiError>(hidden_update).http_status, 404);
    auto hidden_delete = service->delete_record(bob.user_id, "notes", record.id);
    ASSERT_TRUE(std::holds_alternative<dockbase::server::ApiError>(hidden_delete));
    EXPECT_EQ(std::get<dockbase::server::ApiError>(hidden_delete).http_status, 404);
    auto listed = service->list_records(alice.user_id, "notes", 10, 0);
    ASSERT_TRUE(std::holds_alternative<std::vector<dockbase::server::StoredRecord>>(listed));
    EXPECT_EQ(std::get<std::vector<dockbase::server::StoredRecord>>(listed).size(), 1U);

    auto updated =
        service->replace_record(alice.user_id, "notes", record.id, R"({"title":"updated"})");
    ASSERT_TRUE(std::holds_alternative<dockbase::server::StoredRecord>(updated));
    EXPECT_EQ(std::get<dockbase::server::StoredRecord>(updated).document_json,
              R"({"title":"updated"})");
    service.reset();

    service = dockbase::server::RecordService::open(path);
    EXPECT_EQ(service->authenticate(alice.access_token), alice.user_id);
    auto relogin = service->login("alice@example.com", "very-secure-password");
    ASSERT_TRUE(std::holds_alternative<dockbase::server::AuthReply>(relogin));
    auto loaded = service->get_record(alice.user_id, "notes", record.id);
    ASSERT_TRUE(std::holds_alternative<dockbase::server::StoredRecord>(loaded));
    EXPECT_EQ(std::get<dockbase::server::StoredRecord>(loaded).document_json,
              R"({"title":"updated"})");
    auto removed = service->delete_record(alice.user_id, "notes", record.id);
    ASSERT_TRUE(std::holds_alternative<bool>(removed));
    EXPECT_TRUE(std::get<bool>(removed));
}

TEST_F(ServiceTests, StrictCollectionRejectsInvalidRecordsAcrossRestart) {
    const auto user = register_user("schema@example.com");
    service.reset();
    {
        dockbase::SqliteStore store(path);
        store.create_collection(
            "articles",
            R"([{"name":"title","type":"text","required":true},{"name":"views","type":"integer","required":false}])",
            1);
    }
    service = dockbase::server::RecordService::open(path);
    auto missing = service->create_record(user.user_id, "articles", R"({"views":1})");
    ASSERT_TRUE(std::holds_alternative<dockbase::server::ApiError>(missing));
    EXPECT_EQ(std::get<dockbase::server::ApiError>(missing).http_status, 400);
    auto wrong = service->create_record(user.user_id, "articles", R"({"title":7})");
    ASSERT_TRUE(std::holds_alternative<dockbase::server::ApiError>(wrong));
    EXPECT_EQ(std::get<dockbase::server::ApiError>(wrong).http_status, 400);
    auto created = service->create_record(user.user_id, "articles", R"({"title":"one"})");
    ASSERT_TRUE(std::holds_alternative<dockbase::server::StoredRecord>(created));
    const auto id = std::get<dockbase::server::StoredRecord>(created).id;
    const dockbase::RecordFilter valid_filter{"title", R"("one")"};
    auto filtered = service->list_records(user.user_id, "articles", 10, 0,
                                          dockbase::RecordSort::CreatedAscending, valid_filter);
    ASSERT_TRUE(std::holds_alternative<std::vector<dockbase::server::StoredRecord>>(filtered));
    EXPECT_EQ(std::get<std::vector<dockbase::server::StoredRecord>>(filtered).size(), 1U);
    const dockbase::RecordFilter invalid_filter{"title", "7"};
    auto rejected_filter = service->list_records(user.user_id, "articles", 10, 0,
                                                  dockbase::RecordSort::CreatedAscending,
                                                  invalid_filter);
    ASSERT_TRUE(std::holds_alternative<dockbase::server::ApiError>(rejected_filter));
    EXPECT_EQ(std::get<dockbase::server::ApiError>(rejected_filter).http_status, 400);
    auto invalid_update = service->replace_record(user.user_id, "articles", id,
                                                  R"({"title":"one","views":"many"})");
    ASSERT_TRUE(std::holds_alternative<dockbase::server::ApiError>(invalid_update));
    EXPECT_EQ(std::get<dockbase::server::ApiError>(invalid_update).http_status, 400);
    service.reset();
    service = dockbase::server::RecordService::open(path);
    auto loaded = service->get_record(user.user_id, "articles", id);
    ASSERT_TRUE(std::holds_alternative<dockbase::server::StoredRecord>(loaded));
    EXPECT_EQ(std::get<dockbase::server::StoredRecord>(loaded).document_json,
              R"({"title":"one"})");
}

TEST_F(ServiceTests, EnforcesSingleProcessDatabaseLock) {
    EXPECT_THROW(dockbase::server::RecordService::open(path), std::runtime_error);
}

TEST_F(ServiceTests, RefusesSymlinkedDatabaseLock) {
    service.reset();
    const auto sentinel = directory / "sentinel";
    {
        std::ofstream output(sentinel);
        output << "untouched";
    }
    const auto lock_path = std::filesystem::path(path.string() + ".lock");
    ASSERT_TRUE(std::filesystem::remove(lock_path));
    std::filesystem::create_symlink(sentinel, lock_path);
    EXPECT_THROW(dockbase::server::RecordService::open(path), std::system_error);
    std::ifstream input(sentinel);
    std::string contents;
    input >> contents;
    EXPECT_EQ(contents, "untouched");
}

TEST_F(ServiceTests, RefusesLegacyGenSqlSnapshotWithoutChangingItsBytes) {
    service.reset();
    std::filesystem::remove(path);
    const std::string legacy = "HDBSNAP1\0legacy-payload";
    {
        std::ofstream file(path, std::ios::binary);
        file.write(legacy.data(), static_cast<std::streamsize>(legacy.size()));
    }
    EXPECT_THROW((void)dockbase::server::RecordService::open(path), std::runtime_error);
    std::ifstream file(path, std::ios::binary);
    const std::string contents((std::istreambuf_iterator<char>(file)),
                               std::istreambuf_iterator<char>());
    EXPECT_EQ(contents, legacy);
}

TEST_F(ServiceTests, FileStorageIsOwnerScopedIntegrityCheckedAndPersistent) {
    const auto alice = register_user("file-alice@example.com");
    const auto bob = register_user("file-bob@example.com");
    const std::string bytes("hello\0file", 10);
    auto uploaded = service->upload_file(alice.user_id, "notes.txt", "text/plain", bytes);
    ASSERT_TRUE(std::holds_alternative<dockbase::server::StoredFileMetadata>(uploaded));
    const auto metadata = std::get<dockbase::server::StoredFileMetadata>(uploaded);
    EXPECT_EQ(metadata.size, bytes.size());
    auto hidden = service->read_file(bob.user_id, metadata.id);
    ASSERT_TRUE(std::holds_alternative<dockbase::server::ApiError>(hidden));
    EXPECT_EQ(std::get<dockbase::server::ApiError>(hidden).http_status, 404);

    service.reset();
    service = dockbase::server::RecordService::open(path);
    auto loaded = service->read_file(alice.user_id, metadata.id);
    ASSERT_TRUE(std::holds_alternative<dockbase::server::StoredFile>(loaded));
    EXPECT_EQ(std::get<dockbase::server::StoredFile>(loaded).contents, bytes);
    EXPECT_EQ(std::get<dockbase::server::StoredFile>(loaded).metadata.filename, "notes.txt");

    const auto disk_file = directory / "files" / metadata.id;
    {
        std::ofstream corrupted(disk_file, std::ios::binary | std::ios::trunc);
        corrupted << "modified";
    }
    auto integrity_error = service->read_file(alice.user_id, metadata.id);
    ASSERT_TRUE(std::holds_alternative<dockbase::server::ApiError>(integrity_error));
    EXPECT_EQ(std::get<dockbase::server::ApiError>(integrity_error).code, "file_integrity_error");
    {
        std::ofstream restored(disk_file, std::ios::binary | std::ios::trunc);
        restored.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }

    auto removed = service->delete_file(alice.user_id, metadata.id);
    ASSERT_TRUE(std::holds_alternative<bool>(removed));
    EXPECT_TRUE(std::get<bool>(removed));
    auto missing = service->read_file(alice.user_id, metadata.id);
    ASSERT_TRUE(std::holds_alternative<dockbase::server::ApiError>(missing));
    EXPECT_EQ(std::get<dockbase::server::ApiError>(missing).http_status, 404);
}

TEST_F(ServiceTests, RejectsUnsafeFileNamesAndFilesOverConfiguredLimit) {
    auto limited = dockbase::server::RecordService::open(directory / "limited.sqlite",
                                                        directory / "limited-files", 4);
    const auto user = limited->register_user("limit@example.com", "very-secure-password");
    ASSERT_TRUE(std::holds_alternative<dockbase::server::AuthReply>(user));
    const auto id = std::get<dockbase::server::AuthReply>(user).user_id;
    EXPECT_TRUE(std::holds_alternative<dockbase::server::ApiError>(
        limited->upload_file(id, "../secret", "text/plain", "x")));
    const auto oversized =
        limited->upload_file(id, "large.bin", "application/octet-stream", "12345");
    ASSERT_TRUE(std::holds_alternative<dockbase::server::ApiError>(oversized));
    EXPECT_EQ(std::get<dockbase::server::ApiError>(oversized).http_status, 400);
}

TEST_F(ServiceTests, ReportsPendingCleanupWhenDeletedFileCannotBeUnlinked) {
    const auto user = register_user("orphan@example.com");
    auto uploaded =
        service->upload_file(user.user_id, "orphan.bin", "application/octet-stream", "contents");
    ASSERT_TRUE(std::holds_alternative<dockbase::server::StoredFileMetadata>(uploaded));
    const auto metadata = std::get<dockbase::server::StoredFileMetadata>(uploaded);
    const auto disk_file = directory / "files" / metadata.id;
    ASSERT_TRUE(std::filesystem::remove(disk_file));
    ASSERT_TRUE(std::filesystem::create_directory(disk_file));

    auto removed = service->delete_file(user.user_id, metadata.id);
    ASSERT_TRUE(std::holds_alternative<bool>(removed));
    EXPECT_TRUE(std::get<bool>(removed));
    EXPECT_TRUE(service->file_cleanup_pending());
}

TEST_F(ServiceTests, SQLiteConstraintFailureDoesNotPublishRecord) {
    const auto user = register_user("failure@example.com");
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

    auto failed = service->create_record(user.user_id, "notes", R"({"text":"not durable"})");
    ASSERT_TRUE(std::holds_alternative<dockbase::server::ApiError>(failed));
    EXPECT_EQ(std::get<dockbase::server::ApiError>(failed).http_status, 500);
    const auto records = service->list_records(user.user_id, "notes", 10, 0);
    ASSERT_TRUE(std::holds_alternative<std::vector<dockbase::server::StoredRecord>>(records));
    EXPECT_TRUE(std::get<std::vector<dockbase::server::StoredRecord>>(records).empty());
}

TEST_F(ServiceTests, FailedFileMetadataInsertRemovesPublishedFile) {
    const auto user = register_user("upload-failure@example.com");
    sqlite3 *connection = nullptr;
    ASSERT_EQ(sqlite3_open(path.c_str(), &connection), SQLITE_OK);
    char *message = nullptr;
    const int result = sqlite3_exec(connection,
                                    "CREATE TRIGGER reject_file BEFORE INSERT ON _dockbase_files "
                                    "BEGIN SELECT RAISE(ABORT, 'injected failure'); END;",
                                    nullptr, nullptr, &message);
    if (message)
        sqlite3_free(message);
    ASSERT_EQ(result, SQLITE_OK);
    ASSERT_EQ(sqlite3_close(connection), SQLITE_OK);

    const auto failed =
        service->upload_file(user.user_id, "upload.bin", "application/octet-stream", "payload");
    ASSERT_TRUE(std::holds_alternative<dockbase::server::ApiError>(failed));
    EXPECT_EQ(std::get<dockbase::server::ApiError>(failed).code, "file_storage_error");
    EXPECT_TRUE(service->healthy());

    const auto file_directory = directory / "files";
    ASSERT_TRUE(std::filesystem::exists(file_directory));
    EXPECT_TRUE(std::filesystem::is_empty(file_directory));
}

} // namespace
