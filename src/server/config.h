#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <istream>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace dockbase::server {

struct ServerConfig {
    std::string bind_address = "127.0.0.1";
    std::uint16_t port = 8787;
    std::filesystem::path database_path = "dockbase.sqlite";
    std::filesystem::path file_storage_path;
    std::filesystem::path tls_certificate;
    std::filesystem::path tls_private_key;
    std::string cors_allowed_origin;
    std::size_t max_request_bytes = 64 * 1024;
    std::size_t max_file_bytes = 1024 * 1024;
    std::size_t auth_attempts_per_minute = 10;
    bool allow_registration = false;
    std::unordered_set<std::string> public_read_collections;
};

// Parses the documented flat TOML subset and applies DOCKBASE_* overrides.
[[nodiscard]] ServerConfig
parse_server_config(std::istream &input,
                    const std::unordered_map<std::string, std::string> &environment = {});

[[nodiscard]] ServerConfig
load_server_config(const std::filesystem::path &path,
                   const std::unordered_map<std::string, std::string> &environment = {});

} // namespace dockbase::server
