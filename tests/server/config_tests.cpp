#include "server/config.h"

#include <gtest/gtest.h>

#include <sstream>
#include <stdexcept>

TEST(ServerConfigTests, ParsesDefaultsAndExplicitSettings) {
    std::istringstream input(R"(bind_address = "127.0.0.1"
port = 9080
database_path = "./data/service.sqlite"
max_request_bytes = 32768 # bounded bodies
file_storage_path = "./data/files"
max_file_bytes = 2097152
auth_attempts_per_minute = 24
public_read_collections = "news,catalog"
)");
    const auto config = dockbase::server::parse_server_config(input);
    EXPECT_EQ(config.bind_address, "127.0.0.1");
    EXPECT_EQ(config.port, 9080);
    EXPECT_EQ(config.database_path, "./data/service.sqlite");
    EXPECT_EQ(config.max_request_bytes, 32768);
    EXPECT_EQ(config.file_storage_path, "./data/files");
    EXPECT_EQ(config.max_file_bytes, 2097152);
    EXPECT_EQ(config.auth_attempts_per_minute, 24);
    EXPECT_TRUE(config.public_read_collections.contains("news"));
    EXPECT_TRUE(config.public_read_collections.contains("catalog"));
    EXPECT_TRUE(config.tls_certificate.empty());
}

TEST(ServerConfigTests, EnvironmentOverridesConfigValues) {
    std::istringstream input("port = 9080\ndatabase_path = \"old.sqlite\"\n");
    const auto config = dockbase::server::parse_server_config(
        input, {{"DOCKBASE_PORT", "9090"},
                {"DOCKBASE_DATABASE_PATH", "new.sqlite"},
                {"DOCKBASE_CORS_ALLOWED_ORIGIN", "http://localhost:3000"},
                {"DOCKBASE_AUTH_ATTEMPTS_PER_MINUTE", "20"},
                {"DOCKBASE_FILE_STORAGE_PATH", "custom-files"},
                {"DOCKBASE_MAX_FILE_BYTES", "4096"},
                {"DOCKBASE_PUBLIC_READ_COLLECTIONS", "news,catalog"}});
    EXPECT_EQ(config.port, 9090);
    EXPECT_EQ(config.database_path, "new.sqlite");
    EXPECT_EQ(config.cors_allowed_origin, "http://localhost:3000");
    EXPECT_EQ(config.auth_attempts_per_minute, 20);
    EXPECT_EQ(config.file_storage_path, "custom-files");
    EXPECT_EQ(config.max_file_bytes, 4096);
    EXPECT_TRUE(config.public_read_collections.contains("news"));
    EXPECT_TRUE(config.public_read_collections.contains("catalog"));
}

TEST(ServerConfigTests, RejectsInvalidAndUnsafeConfiguration) {
    for (const auto text :
         {"port = 0\n", "port = 65536\n", "unknown = 1\n", "bind_address = \"0.0.0.0\"\n",
          "port = 5\nport = 6\n", "tls_certificate = \"cert.pem\"\n",
          "cors_allowed_origin = \"*\"\n", "auth_attempts_per_minute = 0\n",
          "auth_attempts_per_minute = 1001\n", "public_read_collections = \"news,news\"\n",
          "max_file_bytes = 0\n", "max_file_bytes = 16777217\n",
          "public_read_collections = \"../private\"\n", "public_read_collections = \"news,\"\n"}) {
        std::istringstream input(text);
        EXPECT_THROW((void)dockbase::server::parse_server_config(input), std::invalid_argument)
            << text;
    }
}
