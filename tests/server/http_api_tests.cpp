#include "server/http_api.h"
#include "server/service.h"

#include <gtest/gtest.h>
#include <httplib.h>

#include <filesystem>
#include <regex>
#include <string>
#include <thread>
#include <unistd.h>

namespace {

std::string json_string_field(const std::string &json, const std::string &field) {
    const std::regex expression("\\\"" + field + "\\\":\\\"([^\\\"]+)\\\"");
    std::smatch match;
    if (!std::regex_search(json, match, expression))
        return {};
    return match[1].str();
}

class HttpApiTests : public testing::Test {
  protected:
    void SetUp() override {
        directory = std::filesystem::temp_directory_path() /
                    ("dockbase-http-" + std::to_string(::getpid()));
        std::filesystem::remove_all(directory);
        std::filesystem::create_directories(directory);
        service = dockbase::server::RecordService::open(directory / "service.sqlite");
        config.cors_allowed_origin = "http://localhost:3000";
        config.auth_attempts_per_minute = 3;
        config.allow_registration = true;
        config.public_read_collections.insert("announcements");
        api = std::make_unique<dockbase::server::HttpApi>(*service, config);
        port = api->bind_to_any_port("127.0.0.1");
        ASSERT_GT(port, 0);
        listener = std::thread([this] { EXPECT_TRUE(api->listen_after_bind()); });
        client = std::make_unique<httplib::Client>("127.0.0.1", port);
    }

    void TearDown() override {
        if (api)
            api->stop();
        if (listener.joinable())
            listener.join();
        client.reset();
        api.reset();
        service.reset();
        std::filesystem::remove_all(directory);
    }

    httplib::Headers json_headers() const {
        return {{"Content-Type", "application/json"}, {"Origin", config.cors_allowed_origin}};
    }

    std::filesystem::path directory;
    dockbase::server::ServerConfig config;
    std::unique_ptr<dockbase::server::RecordService> service;
    std::unique_ptr<dockbase::server::HttpApi> api;
    std::unique_ptr<httplib::Client> client;
    std::thread listener;
    int port = 0;
};

class HttpApiLimitTests : public HttpApiTests {
  protected:
    void SetUp() override {
        config.max_request_bytes = 32;
        HttpApiTests::SetUp();
    }
};

TEST_F(HttpApiTests, HealthAuthCrudValidationAndCors) {
    const auto health =
        client->Get("/healthz", httplib::Headers{{"Origin", config.cors_allowed_origin}});
    ASSERT_TRUE(health);
    EXPECT_EQ(health->status, 200);
    EXPECT_NE(health->headers.find("Access-Control-Allow-Origin"), health->headers.end());

    const auto unauthorized = client->Post("/api/collections/notes/records", json_headers(),
                                           R"({"text":"secret"})", "application/json");
    ASSERT_TRUE(unauthorized);
    EXPECT_EQ(unauthorized->status, 401);

    const auto invalid_json =
        client->Post("/api/auth/register", json_headers(), "not-json", "application/json");
    ASSERT_TRUE(invalid_json);
    EXPECT_EQ(invalid_json->status, 400);

    const auto registration = client->Post(
        "/api/auth/register", json_headers(),
        R"({"email":"alice@example.com","password":"very-secure-password"})", "application/json");
    ASSERT_TRUE(registration);
    ASSERT_EQ(registration->status, 201) << registration->body;
    const auto token = json_string_field(registration->body, "access_token");
    ASSERT_FALSE(token.empty());

    const httplib::Headers authorized_headers{{"Authorization", "Bearer " + token},
                                              {"Content-Type", "application/json"}};
    const auto created = client->Post("/api/collections/notes/records", authorized_headers,
                                      R"({"text":"hello"})", "application/json");
    ASSERT_TRUE(created);
    ASSERT_EQ(created->status, 201) << created->body;
    const auto id = json_string_field(created->body, "id");
    ASSERT_EQ(id.size(), 32U);

    const auto public_created =
        client->Post("/api/collections/announcements/records", authorized_headers,
                     R"({"headline":"hello everyone"})", "application/json");
    ASSERT_TRUE(public_created);
    ASSERT_EQ(public_created->status, 201);
    const auto public_id = json_string_field(public_created->body, "id");
    const auto public_list = client->Get("/api/collections/announcements/records");
    ASSERT_TRUE(public_list);
    EXPECT_EQ(public_list->status, 200);
    EXPECT_NE(public_list->body.find("hello everyone"), std::string::npos);
    const auto public_read = client->Get("/api/collections/announcements/records/" + public_id);
    ASSERT_TRUE(public_read);
    EXPECT_EQ(public_read->status, 200);

    const auto private_list = client->Get("/api/collections/notes/records");
    ASSERT_TRUE(private_list);
    EXPECT_EQ(private_list->status, 401);
    const auto public_write = client->Post("/api/collections/announcements/records", json_headers(),
                                           R"({"headline":"unauthorized"})", "application/json");
    ASSERT_TRUE(public_write);
    EXPECT_EQ(public_write->status, 401);

    const auto bob_registration = client->Post(
        "/api/auth/register", json_headers(),
        R"({"email":"bob@example.com","password":"very-secure-password"})", "application/json");
    ASSERT_TRUE(bob_registration);
    ASSERT_EQ(bob_registration->status, 201);
    const auto bob_token = json_string_field(bob_registration->body, "access_token");
    const auto cross_user_read =
        client->Get("/api/collections/notes/records/" + id,
                    httplib::Headers{{"Authorization", "Bearer " + bob_token}});
    ASSERT_TRUE(cross_user_read);
    EXPECT_EQ(cross_user_read->status, 404);

    const auto listed = client->Get("/api/collections/notes/records", authorized_headers);
    ASSERT_TRUE(listed);
    EXPECT_EQ(listed->status, 200);
    EXPECT_NE(listed->body.find("hello"), std::string::npos);

    const auto updated = client->Put("/api/collections/notes/records/" + id, authorized_headers,
                                     R"({"text":"updated"})", "application/json");
    ASSERT_TRUE(updated);
    EXPECT_EQ(updated->status, 200);
    EXPECT_NE(updated->body.find("updated"), std::string::npos);

    const auto deleted = client->Delete("/api/collections/notes/records/" + id, authorized_headers);
    ASSERT_TRUE(deleted);
    EXPECT_EQ(deleted->status, 200);

    const auto logout =
        client->Post("/api/auth/logout", authorized_headers, "", "application/json");
    ASSERT_TRUE(logout);
    EXPECT_EQ(logout->status, 204);
    const auto rejected_after_logout =
        client->Get("/api/collections/notes/records", authorized_headers);
    ASSERT_TRUE(rejected_after_logout);
    EXPECT_EQ(rejected_after_logout->status, 401);
}

TEST_F(HttpApiTests, RenewEndpointRotatesBearerToken) {
    const auto registration = client->Post(
        "/api/auth/register", json_headers(),
        R"({"email":"renew@example.com","password":"very-secure-password"})", "application/json");
    ASSERT_TRUE(registration);
    ASSERT_EQ(registration->status, 201);
    const auto old_token = json_string_field(registration->body, "access_token");
    ASSERT_FALSE(old_token.empty());
    const httplib::Headers old_headers{{"Authorization", "Bearer " + old_token}};
    const auto renewed = client->Post("/api/auth/renew", old_headers);
    ASSERT_TRUE(renewed);
    ASSERT_EQ(renewed->status, 200) << renewed->body;
    const auto new_token = json_string_field(renewed->body, "access_token");
    ASSERT_FALSE(new_token.empty());
    EXPECT_NE(new_token, old_token);
    const auto replay = client->Post("/api/auth/renew", old_headers);
    ASSERT_TRUE(replay);
    EXPECT_EQ(replay->status, 401);
    const httplib::Headers new_headers{{"Authorization", "Bearer " + new_token}};
    const auto logout = client->Post("/api/auth/logout", new_headers);
    ASSERT_TRUE(logout);
    EXPECT_EQ(logout->status, 204);
}

TEST_F(HttpApiTests, ProfileRequiresActiveSessionAndReturnsCanonicalEmail) {
    const auto missing = client->Get("/api/auth/me");
    ASSERT_TRUE(missing);
    EXPECT_EQ(missing->status, 401);
    const auto registration = client->Post(
        "/api/auth/register", json_headers(),
        R"({"email":"Me@Example.com","password":"very-secure-password"})", "application/json");
    ASSERT_TRUE(registration);
    ASSERT_EQ(registration->status, 201);
    const auto token = json_string_field(registration->body, "access_token");
    const httplib::Headers headers{{"Authorization", "Bearer " + token}};
    const auto profile = client->Get("/api/auth/me", headers);
    ASSERT_TRUE(profile);
    ASSERT_EQ(profile->status, 200) << profile->body;
    EXPECT_EQ(json_string_field(profile->body, "email"), "me@example.com");
    EXPECT_EQ(json_string_field(profile->body, "id"),
              json_string_field(registration->body, "user_id"));
    const auto logout = client->Post("/api/auth/logout", headers);
    ASSERT_TRUE(logout);
    EXPECT_EQ(logout->status, 204);
    const auto revoked = client->Get("/api/auth/me", headers);
    ASSERT_TRUE(revoked);
    EXPECT_EQ(revoked->status, 401);
}

TEST_F(HttpApiTests, PasswordChangeRequiresCurrentSecretAndRevokesToken) {
    const auto registration = client->Post(
        "/api/auth/register", json_headers(),
        R"({"email":"change@example.com","password":"very-secure-password"})", "application/json");
    ASSERT_TRUE(registration);
    ASSERT_EQ(registration->status, 201);
    const auto old_token = json_string_field(registration->body, "access_token");
    const httplib::Headers headers{{"Authorization", "Bearer " + old_token},
                                   {"Content-Type", "application/json"}};
    const auto rejected = client->Post(
        "/api/auth/password", headers,
        R"({"current_password":"wrong-password","new_password":"a-new-secure-password"})",
        "application/json");
    ASSERT_TRUE(rejected);
    EXPECT_EQ(rejected->status, 401);
    const auto changed = client->Post(
        "/api/auth/password", headers,
        R"({"current_password":"very-secure-password","new_password":"a-new-secure-password"})",
        "application/json");
    ASSERT_TRUE(changed);
    ASSERT_EQ(changed->status, 200) << changed->body;
    const auto next_token = json_string_field(changed->body, "access_token");
    ASSERT_FALSE(next_token.empty());
    EXPECT_NE(next_token, old_token);
    const auto stale = client->Get("/api/auth/me", headers);
    ASSERT_TRUE(stale);
    EXPECT_EQ(stale->status, 401);
    const httplib::Headers next_headers{{"Authorization", "Bearer " + next_token}};
    const auto profile = client->Get("/api/auth/me", next_headers);
    ASSERT_TRUE(profile);
    EXPECT_EQ(profile->status, 200);
}

TEST_F(HttpApiTests, RecordListReportsScopedTotalAndValidatedSort) {
    const auto alice = client->Post(
        "/api/auth/register", json_headers(),
        R"({"email":"list-alice@example.com","password":"very-secure-password"})",
        "application/json");
    ASSERT_TRUE(alice);
    ASSERT_EQ(alice->status, 201);
    const auto token = json_string_field(alice->body, "access_token");
    const httplib::Headers headers{{"Authorization", "Bearer " + token},
                                   {"Content-Type", "application/json"}};
    for (int index = 0; index < 2; ++index) {
        const auto created = client->Post("/api/collections/notes/records", headers,
                                          R"({"title":"entry"})", "application/json");
        ASSERT_TRUE(created);
        ASSERT_EQ(created->status, 201);
    }
    const auto bob = client->Post(
        "/api/auth/register", json_headers(),
        R"({"email":"list-bob@example.com","password":"very-secure-password"})",
        "application/json");
    ASSERT_TRUE(bob);
    ASSERT_EQ(bob->status, 201);
    const auto bob_token = json_string_field(bob->body, "access_token");
    const httplib::Headers bob_headers{{"Authorization", "Bearer " + bob_token},
                                       {"Content-Type", "application/json"}};
    const auto bob_record = client->Post("/api/collections/notes/records", bob_headers,
                                          R"({"title":"private"})", "application/json");
    ASSERT_TRUE(bob_record);
    ASSERT_EQ(bob_record->status, 201);
    const auto ascending = client->Get("/api/collections/notes/records?limit=1&sort=created_at",
                                        headers);
    const auto descending = client->Get("/api/collections/notes/records?limit=1&sort=-created_at",
                                         headers);
    ASSERT_TRUE(ascending);
    ASSERT_TRUE(descending);
    ASSERT_EQ(ascending->status, 200) << ascending->body;
    ASSERT_EQ(descending->status, 200) << descending->body;
    EXPECT_NE(ascending->body.find("\"total\":2"), std::string::npos);
    EXPECT_NE(descending->body.find("\"total\":2"), std::string::npos);
    EXPECT_NE(json_string_field(ascending->body, "id"),
              json_string_field(descending->body, "id"));
    const auto bob_list = client->Get("/api/collections/notes/records", bob_headers);
    ASSERT_TRUE(bob_list);
    EXPECT_NE(bob_list->body.find("\"total\":1"), std::string::npos);
    const auto invalid = client->Get("/api/collections/notes/records?sort=title", headers);
    ASSERT_TRUE(invalid);
    EXPECT_EQ(invalid->status, 400);
    const auto duplicate = client->Get(
        "/api/collections/notes/records?sort=created_at&sort=-created_at", headers);
    ASSERT_TRUE(duplicate);
    EXPECT_EQ(duplicate->status, 400);
}

TEST_F(HttpApiTests, RejectsDisallowedCorsPreflightAndUnsupportedContentType) {
    const auto preflight =
        client->Options("/api/auth/login", httplib::Headers{{"Origin", "https://evil.example"}});
    ASSERT_TRUE(preflight);
    EXPECT_EQ(preflight->status, 403);

    const auto response = client->Post("/api/auth/login", httplib::Headers{}, "{}", "text/plain");
    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 415);
}

TEST_F(HttpApiTests, RejectsDuplicateKeysInsideNestedRecordObjects) {
    const auto registration = client->Post(
        "/api/auth/register", json_headers(),
        R"({"email":"nested@example.com","password":"very-secure-password"})", "application/json");
    ASSERT_TRUE(registration);
    ASSERT_EQ(registration->status, 201) << registration->body;
    const auto token = json_string_field(registration->body, "access_token");
    const httplib::Headers headers{{"Authorization", "Bearer " + token},
                                   {"Content-Type", "application/json"}};

    const auto response =
        client->Post("/api/collections/notes/records", headers,
                     R"({"profile":{"name":"Alice","name":"Mallory"}})", "application/json");
    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 400);
    EXPECT_NE(response->body.find("invalid_json"), std::string::npos);
}

TEST_F(HttpApiLimitTests, EnforcesConfiguredLimitBeforeParsingAuthAndRecordJson) {
    const auto oversized_auth =
        client->Post("/api/auth/login", json_headers(), std::string(33, 'x'), "application/json");
    ASSERT_TRUE(oversized_auth);
    EXPECT_EQ(oversized_auth->status, 413);

    auto registration = service->register_user("limits@example.com", "very-secure-password");
    ASSERT_TRUE(std::holds_alternative<dockbase::server::AuthReply>(registration));
    const auto token = std::get<dockbase::server::AuthReply>(registration).access_token;
    const httplib::Headers headers{{"Authorization", "Bearer " + token},
                                   {"Content-Type", "application/json"}};
    const std::string document = "{\"value\":\"" + std::string(30, 'x') + "\"}";
    ASSERT_GT(document.size(), 32U);
    const auto oversized_record =
        client->Post("/api/collections/notes/records", headers, document, "application/json");
    ASSERT_TRUE(oversized_record);
    EXPECT_EQ(oversized_record->status, 413);
}

TEST_F(HttpApiTests, BoundsAuthenticationAttemptsPerClient) {
    const std::string body = R"({"email":"missing@example.com","password":"very-secure-password"})";
    for (int attempt = 0; attempt < 3; ++attempt) {
        const auto response =
            client->Post("/api/auth/login", json_headers(), body, "application/json");
        ASSERT_TRUE(response);
        EXPECT_EQ(response->status, 401);
    }
    const auto limited = client->Post("/api/auth/login", json_headers(), body, "application/json");
    ASSERT_TRUE(limited);
    EXPECT_EQ(limited->status, 429);
    EXPECT_EQ(limited->get_header_value("Retry-After"), "60");
}

TEST_F(HttpApiTests, UploadDownloadAndDeleteFilesWithOwnerIsolation) {
    const auto registration =
        client->Post("/api/auth/register", json_headers(),
                     R"({"email":"file-owner@example.com","password":"very-secure-password"})",
                     "application/json");
    ASSERT_TRUE(registration);
    ASSERT_EQ(registration->status, 201) << registration->body;
    const auto token = json_string_field(registration->body, "access_token");
    const httplib::Headers auth{{"Authorization", "Bearer " + token}};

    const std::string bytes("binary\0payload", 14);
    auto upload_headers = auth;
    upload_headers.emplace("X-File-Name", "report.bin");
    const auto uploaded =
        client->Post("/api/files", upload_headers, bytes, "application/octet-stream");
    ASSERT_TRUE(uploaded);
    ASSERT_EQ(uploaded->status, 201) << uploaded->body;
    const auto id = json_string_field(uploaded->body, "id");
    ASSERT_EQ(id.size(), 32U);

    const auto bob_registration = client->Post(
        "/api/auth/register", json_headers(),
        R"({"email":"other-file-owner@example.com","password":"very-secure-password"})",
        "application/json");
    ASSERT_TRUE(bob_registration);
    ASSERT_EQ(bob_registration->status, 201);
    const auto bob_token = json_string_field(bob_registration->body, "access_token");
    const auto hidden =
        client->Get("/api/files/" + id, httplib::Headers{{"Authorization", "Bearer " + bob_token}});
    ASSERT_TRUE(hidden);
    EXPECT_EQ(hidden->status, 404);

    const auto downloaded = client->Get("/api/files/" + id, auth);
    ASSERT_TRUE(downloaded);
    EXPECT_EQ(downloaded->status, 200);
    EXPECT_EQ(downloaded->body, bytes);
    EXPECT_EQ(downloaded->get_header_value("Content-Disposition"),
              "attachment; filename=\"report.bin\"");

    const auto deleted = client->Delete("/api/files/" + id, auth);
    ASSERT_TRUE(deleted);
    EXPECT_EQ(deleted->status, 200);
    const auto absent = client->Get("/api/files/" + id, auth);
    ASSERT_TRUE(absent);
    EXPECT_EQ(absent->status, 404);
}

} // namespace
