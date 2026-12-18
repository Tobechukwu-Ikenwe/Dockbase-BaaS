#include "server/config.h"

#include <arpa/inet.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <unordered_set>

namespace dockbase::server {
namespace {

std::string_view trim(std::string_view value) {
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front())))
        value.remove_prefix(1);
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back())))
        value.remove_suffix(1);
    return value;
}

std::string parse_string(std::string_view value, const std::string &key) {
    value = trim(value);
    if (value.size() < 2 || value.front() != '"' || value.back() != '"')
        throw std::invalid_argument("Configuration value must be a quoted string: " + key);
    value.remove_prefix(1);
    value.remove_suffix(1);
    std::string result;
    result.reserve(value.size());
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (value[i] != '\\') {
            if (value[i] == '"')
                throw std::invalid_argument("Unexpected quote in configuration string: " + key);
            result.push_back(value[i]);
            continue;
        }
        if (++i == value.size())
            throw std::invalid_argument("Incomplete escape in configuration string: " + key);
        switch (value[i]) {
        case '"':
        case '\\':
            result.push_back(value[i]);
            break;
        case 'n':
            result.push_back('\n');
            break;
        case 't':
            result.push_back('\t');
            break;
        default:
            throw std::invalid_argument("Unsupported escape in configuration string: " + key);
        }
    }
    if (result.find('\0') != std::string::npos)
        throw std::invalid_argument("NUL is not allowed in configuration strings: " + key);
    return result;
}

bool valid_collection_name(std::string_view name) {
    return !name.empty() && name.size() <= 64 &&
           std::all_of(name.begin(), name.end(), [](char value) {
               const auto byte = static_cast<unsigned char>(value);
               return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
                      (byte >= '0' && byte <= '9') || value == '_' || value == '-';
           });
}

std::unordered_set<std::string> parse_public_collections(std::string_view value,
                                                         const std::string &key) {
    std::unordered_set<std::string> result;
    value = trim(value);
    while (!value.empty()) {
        const auto comma = value.find(',');
        const auto name = trim(value.substr(0, comma));
        if (!valid_collection_name(name) || !result.emplace(name).second)
            throw std::invalid_argument("Invalid or duplicate collection in " + key);
        if (result.size() > 128)
            throw std::invalid_argument("At most 128 public-read collections may be configured");
        if (comma == std::string_view::npos)
            break;
        value.remove_prefix(comma + 1);
        if (trim(value).empty())
            throw std::invalid_argument("Empty collection in " + key);
    }
    return result;
}

std::uint64_t parse_unsigned(std::string_view value, const std::string &key) {
    value = trim(value);
    std::uint64_t result = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), result);
    if (error != std::errc{} || end != value.data() + value.size())
        throw std::invalid_argument("Configuration value must be an unsigned integer: " + key);
    return result;
}

bool is_loopback(std::string_view host) {
    if (host == "localhost")
        return true;
    in_addr ipv4{};
    const std::string host_string(host);
    if (::inet_pton(AF_INET, host_string.c_str(), &ipv4) == 1)
        return (ntohl(ipv4.s_addr) >> 24U) == 127U;
    in6_addr ipv6{};
    return ::inet_pton(AF_INET6, host_string.c_str(), &ipv6) == 1 && IN6_IS_ADDR_LOOPBACK(&ipv6);
}

void assign(ServerConfig &config, const std::string &key, std::string_view value) {
    if (key == "bind_address")
        config.bind_address = parse_string(value, key);
    else if (key == "database_path")
        config.database_path = parse_string(value, key);
    else if (key == "file_storage_path")
        config.file_storage_path = parse_string(value, key);
    else if (key == "tls_certificate")
        config.tls_certificate = parse_string(value, key);
    else if (key == "tls_private_key")
        config.tls_private_key = parse_string(value, key);
    else if (key == "cors_allowed_origin")
        config.cors_allowed_origin = parse_string(value, key);
    else if (key == "public_read_collections")
        config.public_read_collections = parse_public_collections(parse_string(value, key), key);
    else if (key == "allow_registration") {
        const auto enabled = trim(value);
        if (enabled != "true" && enabled != "false")
            throw std::invalid_argument("allow_registration must be true or false");
        config.allow_registration = enabled == "true";
    }
    else if (key == "port") {
        const auto number = parse_unsigned(value, key);
        if (number == 0 || number > UINT16_MAX)
            throw std::invalid_argument("port must be between 1 and 65535");
        config.port = static_cast<std::uint16_t>(number);
    } else if (key == "max_request_bytes") {
        const auto number = parse_unsigned(value, key);
        if (number < 1024 || number > std::uint64_t{1024} * 1024U)
            throw std::invalid_argument("max_request_bytes must be between 1024 and 1048576");
        config.max_request_bytes = static_cast<std::size_t>(number);
    } else if (key == "max_file_bytes") {
        const auto number = parse_unsigned(value, key);
        if (number == 0 || number > std::uint64_t{16} * 1024U * 1024U)
            throw std::invalid_argument("max_file_bytes must be between 1 and 16777216");
        config.max_file_bytes = static_cast<std::size_t>(number);
    } else if (key == "auth_attempts_per_minute") {
        const auto number = parse_unsigned(value, key);
        if (number == 0 || number > 1000)
            throw std::invalid_argument("auth_attempts_per_minute must be between 1 and 1000");
        config.auth_attempts_per_minute = static_cast<std::size_t>(number);
    } else {
        throw std::invalid_argument("Unknown server configuration key: " + key);
    }
}

void validate(const ServerConfig &config) {
    if (config.bind_address.empty() || config.database_path.empty())
        throw std::invalid_argument("bind_address and database_path must not be empty");
    const bool has_certificate = !config.tls_certificate.empty();
    const bool has_private_key = !config.tls_private_key.empty();
    if (has_certificate != has_private_key)
        throw std::invalid_argument(
            "tls_certificate and tls_private_key must be configured together");
    if (!is_loopback(config.bind_address) && !has_certificate)
        throw std::invalid_argument("Non-loopback binds require TLS certificate and private key");
    if (!config.cors_allowed_origin.empty()) {
        const auto origin = std::string_view(config.cors_allowed_origin);
        const auto scheme = origin.starts_with("https://")  ? 8U
                            : origin.starts_with("http://") ? 7U
                                                            : 0U;
        if (scheme == 0 || origin.size() <= scheme ||
            origin.find('/', scheme) != std::string_view::npos ||
            origin.find_first_of(" \t\r\n*") != std::string_view::npos)
            throw std::invalid_argument("cors_allowed_origin must be one exact HTTP(S) origin");
    }
}

} // namespace

ServerConfig parse_server_config(std::istream &input,
                                 const std::unordered_map<std::string, std::string> &environment) {
    ServerConfig config;
    std::unordered_set<std::string> seen;
    std::string line;
    std::size_t line_number = 0;
    while (std::getline(input, line)) {
        ++line_number;
        bool quoted = false;
        bool escaped = false;
        for (std::size_t i = 0; i < line.size(); ++i) {
            if (escaped) {
                escaped = false;
            } else if (quoted && line[i] == '\\') {
                escaped = true;
            } else if (line[i] == '"') {
                quoted = !quoted;
            } else if (line[i] == '#' && !quoted) {
                line.resize(i);
                break;
            }
        }
        const auto content = trim(line);
        if (content.empty())
            continue;
        const auto equal = content.find('=');
        if (equal == std::string_view::npos)
            throw std::invalid_argument("Expected key = value at configuration line " +
                                        std::to_string(line_number));
        const std::string key(trim(content.substr(0, equal)));
        if (key.empty() || !seen.insert(key).second)
            throw std::invalid_argument("Empty or duplicate configuration key at line " +
                                        std::to_string(line_number));
        assign(config, key, content.substr(equal + 1));
    }
    if (input.bad())
        throw std::runtime_error("Failed while reading server configuration");

    constexpr std::string_view prefixes[] = {"DOCKBASE_BIND_ADDRESS",
                                             "DOCKBASE_PORT",
                                             "DOCKBASE_DATABASE_PATH",
                                             "DOCKBASE_TLS_CERTIFICATE",
                                             "DOCKBASE_TLS_PRIVATE_KEY",
                                             "DOCKBASE_CORS_ALLOWED_ORIGIN",
                                             "DOCKBASE_MAX_REQUEST_BYTES",
                                             "DOCKBASE_AUTH_ATTEMPTS_PER_MINUTE",
                                             "DOCKBASE_PUBLIC_READ_COLLECTIONS",
                                             "DOCKBASE_FILE_STORAGE_PATH",
                                             "DOCKBASE_MAX_FILE_BYTES",
                                             "DOCKBASE_ALLOW_REGISTRATION"};
    constexpr std::string_view keys[] = {"bind_address",
                                         "port",
                                         "database_path",
                                         "tls_certificate",
                                         "tls_private_key",
                                         "cors_allowed_origin",
                                         "max_request_bytes",
                                         "auth_attempts_per_minute",
                                         "public_read_collections",
                                         "file_storage_path",
                                         "max_file_bytes",
                                         "allow_registration"};
    for (std::size_t i = 0; i < std::size(prefixes); ++i) {
        if (const auto found = environment.find(std::string(prefixes[i]));
            found != environment.end()) {
            if (keys[i] == "port" || keys[i] == "max_request_bytes" ||
                keys[i] == "auth_attempts_per_minute" || keys[i] == "max_file_bytes" ||
                keys[i] == "allow_registration")
                assign(config, std::string(keys[i]), found->second);
            else if (keys[i] == "public_read_collections")
                config.public_read_collections =
                    parse_public_collections(found->second, std::string(prefixes[i]));
            else {
                if (keys[i] == "bind_address")
                    config.bind_address = found->second;
                else if (keys[i] == "database_path")
                    config.database_path = found->second;
                else if (keys[i] == "file_storage_path")
                    config.file_storage_path = found->second;
                else if (keys[i] == "tls_certificate")
                    config.tls_certificate = found->second;
                else if (keys[i] == "tls_private_key")
                    config.tls_private_key = found->second;
                else
                    config.cors_allowed_origin = found->second;
            }
        }
    }
    validate(config);
    return config;
}

ServerConfig load_server_config(const std::filesystem::path &path,
                                const std::unordered_map<std::string, std::string> &environment) {
    std::ifstream input(path);
    if (!input)
        throw std::runtime_error("Cannot open server config: " + path.string());
    auto effective_environment = environment;
    constexpr const char *keys[] = {"DOCKBASE_BIND_ADDRESS",
                                    "DOCKBASE_PORT",
                                    "DOCKBASE_DATABASE_PATH",
                                    "DOCKBASE_TLS_CERTIFICATE",
                                    "DOCKBASE_TLS_PRIVATE_KEY",
                                    "DOCKBASE_CORS_ALLOWED_ORIGIN",
                                    "DOCKBASE_MAX_REQUEST_BYTES",
                                    "DOCKBASE_AUTH_ATTEMPTS_PER_MINUTE",
                                    "DOCKBASE_PUBLIC_READ_COLLECTIONS",
                                    "DOCKBASE_FILE_STORAGE_PATH",
                                    "DOCKBASE_MAX_FILE_BYTES",
                                    "DOCKBASE_ALLOW_REGISTRATION"};
    for (const auto *key : keys) {
        if (const auto *value = std::getenv(key); value && !effective_environment.contains(key))
            effective_environment.emplace(key, value);
    }
    return parse_server_config(input, effective_environment);
}

} // namespace dockbase::server
