#include "server/http_api.h"
#include "server/admin_ui.h"

#include <httplib.h>
#include <yyjson.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace dockbase::server {
namespace {

using JsonDocument = std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)>;
constexpr std::size_t kMaxDocumentBytes = std::size_t{64} * 1024U;

void append_json_string(std::string &output, std::string_view value) {
    static constexpr char hex[] = "0123456789abcdef";
    output.push_back('"');
    for (const auto byte : value) {
        const auto ch = static_cast<unsigned char>(byte);
        switch (ch) {
        case '"':
            output.append("\\\"");
            break;
        case '\\':
            output.append("\\\\");
            break;
        case '\b':
            output.append("\\b");
            break;
        case '\f':
            output.append("\\f");
            break;
        case '\n':
            output.append("\\n");
            break;
        case '\r':
            output.append("\\r");
            break;
        case '\t':
            output.append("\\t");
            break;
        default:
            if (ch < 0x20U) {
                output.append("\\u00");
                output.push_back(hex[ch >> 4U]);
                output.push_back(hex[ch & 0x0fU]);
            } else {
                output.push_back(static_cast<char>(ch));
            }
        }
    }
    output.push_back('"');
}

void set_json(httplib::Response &response, int status, std::string body) {
    response.status = status;
    response.set_content(std::move(body), "application/json; charset=utf-8");
    response.set_header("Cache-Control", "no-store");
    response.set_header("X-Content-Type-Options", "nosniff");
}

void set_error(httplib::Response &response, const ApiError &failure) {
    std::string body = R"({"error":{"code":)";
    append_json_string(body, failure.code);
    body.append(R"(,"message":)");
    append_json_string(body, failure.message);
    body.append("}}");
    set_json(response, failure.http_status, std::move(body));
}

JsonDocument parse_json_object(std::string_view body) {
    JsonDocument document(yyjson_read(body.data(), body.size(), YYJSON_READ_NOFLAG),
                          yyjson_doc_free);
    if (!document || !yyjson_is_obj(yyjson_doc_get_root(document.get())))
        return {nullptr, yyjson_doc_free};
    std::vector<const yyjson_val *> pending{yyjson_doc_get_root(document.get())};
    while (!pending.empty()) {
        const auto *value = pending.back();
        pending.pop_back();
        if (yyjson_is_obj(value)) {
            std::unordered_set<std::string_view> keys;
            yyjson_obj_iter iterator;
            yyjson_obj_iter_init(value, &iterator);
            while (auto *key = yyjson_obj_iter_next(&iterator)) {
                const std::string_view name(yyjson_get_str(key), yyjson_get_len(key));
                if (!keys.insert(name).second)
                    return {nullptr, yyjson_doc_free};
                pending.push_back(yyjson_obj_iter_get_val(key));
            }
        } else if (yyjson_is_arr(value)) {
            yyjson_arr_iter iterator;
            yyjson_arr_iter_init(value, &iterator);
            while (auto *item = yyjson_arr_iter_next(&iterator))
                pending.push_back(item);
        }
    }
    return document;
}

std::optional<std::string_view> string_field(const yyjson_val *object, const char *name) {
    const auto *value = yyjson_obj_get(object, name);
    if (!yyjson_is_str(value))
        return std::nullopt;
    return std::string_view(yyjson_get_str(value), yyjson_get_len(value));
}

bool is_json_content_type(const httplib::Request &request) {
    const auto header = request.get_header_value("Content-Type");
    const auto semicolon = header.find(';');
    std::string_view type(header.data(),
                          semicolon == std::string::npos ? header.size() : semicolon);
    while (!type.empty() && std::isspace(static_cast<unsigned char>(type.back())))
        type.remove_suffix(1);
    while (!type.empty() && std::isspace(static_cast<unsigned char>(type.front())))
        type.remove_prefix(1);
    constexpr std::string_view expected = "application/json";
    if (type.size() != expected.size())
        return false;
    return std::equal(type.begin(), type.end(), expected.begin(), [](char left, char right) {
        return std::tolower(static_cast<unsigned char>(left)) == right;
    });
}

bool has_exact_credentials(const yyjson_val *object) {
    return yyjson_obj_size(object) == 2 && yyjson_obj_get(object, "email") != nullptr &&
           yyjson_obj_get(object, "password") != nullptr;
}

std::optional<std::string> canonical_document(const httplib::Request &request,
                                              std::size_t maximum_bytes,
                                              httplib::Response &response) {
    if (!is_json_content_type(request)) {
        set_error(response,
                  {415, "unsupported_media_type", "Content-Type must be application/json"});
        return std::nullopt;
    }
    if (request.body.empty() || request.body.size() > maximum_bytes) {
        set_error(response, {413, "request_too_large", "JSON body exceeds the configured limit"});
        return std::nullopt;
    }
    auto document = parse_json_object(request.body);
    if (!document) {
        set_error(response, {400, "invalid_json",
                             "Request body must be a valid JSON object with unique keys"});
        return std::nullopt;
    }
    std::size_t output_size = 0;
    std::unique_ptr<char, decltype(&std::free)> output(
        yyjson_write(document.get(), YYJSON_WRITE_NOFLAG, &output_size), std::free);
    if (!output || output_size > kMaxDocumentBytes) {
        set_error(response, {400, "invalid_json", "Could not normalize request JSON"});
        return std::nullopt;
    }
    return std::string(output.get(), output_size);
}

std::string record_json(const StoredRecord &record) {
    std::string output = R"({"id":)";
    append_json_string(output, record.id);
    output.append(R"(,"collection":)");
    append_json_string(output, record.collection);
    output.append(R"(,"data":)");
    output.append(record.document_json);
    output.push_back('}');
    return output;
}

std::string records_json(const std::vector<StoredRecord> &records, std::size_t limit,
                         std::size_t offset, std::size_t total, dockbase::RecordSort sort) {
    std::string output = R"({"items":[)";
    bool first = true;
    for (const auto &record : records) {
        if (!first)
            output.push_back(',');
        first = false;
        output.append(record_json(record));
    }
    output.append("],\"limit\":");
    output.append(std::to_string(limit));
    output.append(",\"offset\":");
    output.append(std::to_string(offset));
    output.append(",\"total\":");
    output.append(std::to_string(total));
    output.append(",\"sort\":");
    append_json_string(output, sort == dockbase::RecordSort::CreatedDescending
                                   ? "-created_at" : "created_at");
    output.append("}");
    return output;
}

std::string file_json(const StoredFileMetadata &file) {
    std::string output = R"({"id":)";
    append_json_string(output, file.id);
    output.append(R"(,"filename":)");
    append_json_string(output, file.filename);
    output.append(R"(,"content_type":)");
    append_json_string(output, file.content_type);
    output.append(R"(,"size":)" + std::to_string(file.size) + "}");
    return output;
}

std::string auth_json(const AuthReply &auth) {
    std::string json = R"({"user_id":)";
    append_json_string(json, auth.user_id);
    json.append(R"(,"access_token":)");
    append_json_string(json, auth.access_token);
    json.append(R"(,"token_type":"Bearer","expires_in":43200})");
    return json;
}

std::string user_json(const UserProfile &user) {
    std::string json = R"({"id":)";
    append_json_string(json, user.id);
    json.append(R"(,"email":)");
    append_json_string(json, user.email);
    json.append(user.is_admin ? R"(,"is_admin":true})" : R"(,"is_admin":false})");
    return json;
}

std::string collection_json(const dockbase::CollectionRow &collection) {
    std::string json = R"({"name":)";
    append_json_string(json, collection.name);
    json.append(R"(,"fields":)");
    json.append(collection.fields_json);
    json.append(collection.strict_schema ? R"(,"strict_schema":true})"
                                         : R"(,"strict_schema":false})");
    json.pop_back();
    json.append(R"(,"read_rule":)");
    append_json_string(json, collection.read_rule);
    json.push_back('}');
    return json;
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
std::optional<std::size_t> query_number(const httplib::Request &request, const char *name,
                                        std::size_t fallback, std::size_t maximum) {
    if (!request.has_param(name))
        return fallback;
    if (request.get_param_value_count(name) != 1)
        return std::nullopt;
    const auto value = request.get_param_value(name);
    std::size_t parsed = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsed);
    if (error != std::errc{} || end != value.data() + value.size() || parsed > maximum)
        return std::nullopt;
    return parsed;
}

std::optional<dockbase::RecordSort> query_sort(const httplib::Request &request) {
    if (!request.has_param("sort"))
        return dockbase::RecordSort::CreatedAscending;
    if (request.get_param_value_count("sort") != 1)
        return std::nullopt;
    const auto value = request.get_param_value("sort");
    if (value == "created_at")
        return dockbase::RecordSort::CreatedAscending;
    if (value == "-created_at")
        return dockbase::RecordSort::CreatedDescending;
    return std::nullopt;
}
// NOLINTEND(bugprone-easily-swappable-parameters)

std::optional<std::string> owner_for(const httplib::Request &request, RecordService &service,
                                     httplib::Response &response) {
    const auto authorization = request.get_header_value("Authorization");
    constexpr std::string_view prefix = "Bearer ";
    if (authorization.size() <= prefix.size() ||
        std::string_view(authorization).substr(0, prefix.size()) != prefix) {
        set_error(response, {401, "unauthenticated", "A bearer token is required"});
        return std::nullopt;
    }
    auto owner = service.authenticate(std::string_view(authorization).substr(prefix.size()));
    if (!owner)
        set_error(response, {401, "unauthenticated", "Bearer token is invalid or expired"});
    return owner;
}

std::optional<std::string> read_scope_for(const httplib::Request &request, RecordService &service,
                                          const ServerConfig &config, std::string_view collection,
                                          httplib::Response &response) {
    const auto rule = config.public_read_collections.contains(std::string(collection))
                          ? std::string("public")
                          : service.collection_read_rule(collection).value_or("owner");
    if (rule == "owner")
        return owner_for(request, service, response);
    if (rule == "authenticated") {
        if (!owner_for(request, service, response))
            return std::nullopt;
        return std::string{};
    }
    if (rule != "public") {
        set_error(response, {403, "invalid_read_rule", "Collection read rule is invalid"});
        return std::nullopt;
    }
    if (request.has_header("Authorization") && !owner_for(request, service, response))
        return std::nullopt;
    return std::string{};
}

bool match_origin(const httplib::Request &request, const std::string &allowed_origin) {
    return !allowed_origin.empty() && request.has_header("Origin") &&
           request.get_header_value("Origin") == allowed_origin;
}

void add_cors_headers(const httplib::Request &request, httplib::Response &response,
                      const std::string &allowed_origin) {
    if (!match_origin(request, allowed_origin))
        return;
    response.set_header("Access-Control-Allow-Origin", allowed_origin);
    response.set_header("Vary", "Origin");
}

} // namespace

struct HttpApi::Impl {
    struct AuthWindow {
        std::chrono::steady_clock::time_point started;
        std::chrono::steady_clock::time_point touched;
        std::size_t requests = 0;
    };

    Impl(RecordService &record_service, const ServerConfig &server_config)
        : service(record_service), config(server_config) {
        if (config.tls_certificate.empty()) {
            server = std::make_unique<httplib::Server>();
        } else {
            const auto certificate = config.tls_certificate.string();
            const auto private_key = config.tls_private_key.string();
            server = std::make_unique<httplib::SSLServer>(certificate.c_str(), private_key.c_str());
            if (!server->is_valid())
                throw std::runtime_error("Could not load configured TLS certificate/key");
        }
        server->new_task_queue = [] { return new httplib::ThreadPool(1, 1, 32); };
        server->set_payload_max_length(std::max(config.max_request_bytes, config.max_file_bytes));
        server->set_read_timeout(5, 0);
        server->set_write_timeout(10, 0);
        server->set_keep_alive_max_count(20);

        const auto admin_page = [](const httplib::Request &, httplib::Response &response) {
            response.status = 200;
            response.set_content(std::string(kAdminHtml), "text/html; charset=utf-8");
            response.set_header("Cache-Control", "no-store");
            response.set_header("X-Content-Type-Options", "nosniff");
            response.set_header("Content-Security-Policy", "default-src 'self'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; connect-src 'self'; base-uri 'none'; frame-ancestors 'none'");
        };
        server->Get("/admin", admin_page);
        server->Get("/admin/", admin_page);

        server->Get(
            "/healthz", [this](const httplib::Request &request, httplib::Response &response) {
                add_cors_headers(request, response, config.cors_allowed_origin);
                if (!service.healthy()) {
                    set_json(response, 503, R"({"status":"unavailable"})");
                    return;
                }
                if (service.file_cleanup_pending()) {
                    set_json(response, 200, R"({"status":"degraded","file_cleanup_pending":true})");
                    return;
                }
                set_json(response, 200, R"({"status":"ok"})");
            });

        server->Options(R"(/api/.*)", [this](const httplib::Request &request,
                                             httplib::Response &response) {
            add_cors_headers(request, response, config.cors_allowed_origin);
            if (!match_origin(request, config.cors_allowed_origin)) {
                set_error(response, {403, "origin_not_allowed", "Browser origin is not allowed"});
                return;
            }
            response.set_header("Access-Control-Allow-Methods", "GET, POST, PUT, DELETE, OPTIONS");
            response.set_header("Access-Control-Allow-Headers",
                                "Authorization, Content-Type, X-File-Name");
            response.set_header("Access-Control-Max-Age", "600");
            response.status = 204;
        });

        server->Post("/api/auth/register", [this](const httplib::Request &request,
                                                  httplib::Response &response) {
            add_cors_headers(request, response, config.cors_allowed_origin);
            if (!config.allow_registration) {
                set_error(response, {403, "registration_disabled", "Public registration is disabled"});
                return;
            }
            if (!allow_auth_attempt(request.remote_addr)) {
                response.set_header("Retry-After", "60");
                set_error(response, {429, "rate_limited", "Too many authentication requests"});
                return;
            }
            if (!is_json_content_type(request)) {
                set_error(response,
                          {415, "unsupported_media_type", "Content-Type must be application/json"});
                return;
            }
            if (request.body.size() > config.max_request_bytes) {
                set_error(response,
                          {413, "request_too_large", "Request body exceeds configured limit"});
                return;
            }
            const auto body = parse_json_object(request.body);
            if (!body) {
                set_error(response, {400, "invalid_json", "Expected a bounded JSON object"});
                return;
            }
            if (!has_exact_credentials(yyjson_doc_get_root(body.get()))) {
                set_error(response, {400, "invalid_credentials",
                                     "Only email and password fields are accepted"});
                return;
            }
            const auto email = string_field(yyjson_doc_get_root(body.get()), "email");
            const auto password = string_field(yyjson_doc_get_root(body.get()), "password");
            if (!email || !password) {
                set_error(response,
                          {400, "invalid_credentials", "email and password must be strings"});
                return;
            }
            auto result = service.register_user(*email, *password);
            if (const auto *failure = std::get_if<ApiError>(&result)) {
                set_error(response, *failure);
                return;
            }
            set_json(response, 201, auth_json(std::get<AuthReply>(result)));
        });

        server->Post("/api/auth/login", [this](const httplib::Request &request,
                                               httplib::Response &response) {
            add_cors_headers(request, response, config.cors_allowed_origin);
            if (!allow_auth_attempt(request.remote_addr)) {
                response.set_header("Retry-After", "60");
                set_error(response, {429, "rate_limited", "Too many authentication requests"});
                return;
            }
            if (!is_json_content_type(request)) {
                set_error(response,
                          {415, "unsupported_media_type", "Content-Type must be application/json"});
                return;
            }
            if (request.body.size() > config.max_request_bytes) {
                set_error(response,
                          {413, "request_too_large", "Request body exceeds configured limit"});
                return;
            }
            const auto body = parse_json_object(request.body);
            if (!body) {
                set_error(response, {400, "invalid_json", "Expected a bounded JSON object"});
                return;
            }
            if (!has_exact_credentials(yyjson_doc_get_root(body.get()))) {
                set_error(response, {400, "invalid_credentials",
                                     "Only email and password fields are accepted"});
                return;
            }
            const auto email = string_field(yyjson_doc_get_root(body.get()), "email");
            const auto password = string_field(yyjson_doc_get_root(body.get()), "password");
            if (!email || !password) {
                set_error(response,
                          {400, "invalid_credentials", "email and password must be strings"});
                return;
            }
            auto result = service.login(*email, *password);
            if (const auto *failure = std::get_if<ApiError>(&result)) {
                set_error(response, *failure);
                return;
            }
            set_json(response, 200, auth_json(std::get<AuthReply>(result)));
        });

        server->Post("/api/auth/logout", [this](const httplib::Request &request,
                                                httplib::Response &response) {
            add_cors_headers(request, response, config.cors_allowed_origin);
            const auto owner = owner_for(request, service, response);
            if (!owner)
                return;
            const auto authorization = request.get_header_value("Authorization");
            constexpr std::string_view prefix = "Bearer ";
            if (!service.logout(std::string_view(authorization).substr(prefix.size()))) {
                set_error(response, {401, "unauthenticated", "Bearer token is invalid or expired"});
                return;
            }
            response.status = 204;
            response.set_header("Cache-Control", "no-store");
        });

        server->Post("/api/auth/renew", [this](const httplib::Request &request,
                                               httplib::Response &response) {
            add_cors_headers(request, response, config.cors_allowed_origin);
            const auto authorization = request.get_header_value("Authorization");
            constexpr std::string_view prefix = "Bearer ";
            if (authorization.size() <= prefix.size() ||
                std::string_view(authorization).substr(0, prefix.size()) != prefix) {
                set_error(response, {401, "unauthenticated", "A bearer token is required"});
                return;
            }
            auto result = service.renew_session(
                std::string_view(authorization).substr(prefix.size()));
            if (const auto *failure = std::get_if<ApiError>(&result)) {
                set_error(response, *failure);
                return;
            }
            set_json(response, 200, auth_json(std::get<AuthReply>(result)));
        });

        server->Post("/api/auth/password", [this](const httplib::Request &request,
                                                  httplib::Response &response) {
            add_cors_headers(request, response, config.cors_allowed_origin);
            const auto authorization = request.get_header_value("Authorization");
            constexpr std::string_view prefix = "Bearer ";
            if (authorization.size() <= prefix.size() ||
                std::string_view(authorization).substr(0, prefix.size()) != prefix) {
                set_error(response, {401, "unauthenticated", "A bearer token is required"});
                return;
            }
            if (!allow_auth_attempt(request.remote_addr)) {
                response.set_header("Retry-After", "60");
                set_error(response, {429, "rate_limited", "Too many authentication requests"});
                return;
            }
            if (!is_json_content_type(request)) {
                set_error(response,
                          {415, "unsupported_media_type", "Content-Type must be application/json"});
                return;
            }
            if (request.body.size() > config.max_request_bytes) {
                set_error(response,
                          {413, "request_too_large", "Request body exceeds configured limit"});
                return;
            }
            const auto body = parse_json_object(request.body);
            const auto *root = body ? yyjson_doc_get_root(body.get()) : nullptr;
            if (!root || yyjson_obj_size(root) != 2 ||
                !yyjson_obj_get(root, "current_password") ||
                !yyjson_obj_get(root, "new_password")) {
                set_error(response, {400, "invalid_json",
                                     "Expected current_password and new_password only"});
                return;
            }
            const auto current = string_field(root, "current_password");
            const auto replacement = string_field(root, "new_password");
            if (!current || !replacement) {
                set_error(response, {400, "invalid_password", "Passwords must be strings"});
                return;
            }
            auto result = service.change_password(
                std::string_view(authorization).substr(prefix.size()), *current, *replacement);
            if (const auto *failure = std::get_if<ApiError>(&result)) {
                set_error(response, *failure);
                return;
            }
            set_json(response, 200, auth_json(std::get<AuthReply>(result)));
        });

        server->Get("/api/auth/me", [this](const httplib::Request &request,
                                           httplib::Response &response) {
            add_cors_headers(request, response, config.cors_allowed_origin);
            const auto owner = owner_for(request, service, response);
            if (!owner)
                return;
            auto result = service.profile(*owner);
            if (const auto *failure = std::get_if<ApiError>(&result)) {
                set_error(response, *failure);
                return;
            }
            set_json(response, 200, user_json(std::get<UserProfile>(result)));
        });

        server->Get("/api/admin/users", [this](const httplib::Request &request,
                                                httplib::Response &response) {
            const auto owner = owner_for(request, service, response);
            if (!owner) return;
            auto result = service.list_users(*owner);
            if (const auto *failure = std::get_if<ApiError>(&result)) {
                set_error(response, *failure); return;
            }
            std::string json = R"({"items":[)";
            for (const auto &user : std::get<std::vector<UserProfile>>(result)) {
                if (json.back() != '[') json.push_back(',');
                json.append(user_json(user));
            }
            set_json(response, 200, json + "]}");
        });

        server->Post("/api/admin/users", [this](const httplib::Request &request,
                                                 httplib::Response &response) {
            const auto owner = owner_for(request, service, response);
            if (!owner) return;
            auto body = canonical_document(request, config.max_request_bytes, response);
            if (!body) return;
            auto parsed = parse_json_object(*body);
            const auto *root = yyjson_doc_get_root(parsed.get());
            if (!has_exact_credentials(root)) {
                set_error(response, {400, "invalid_user", "Expected email and password only"}); return;
            }
            const auto email = string_field(root, "email");
            const auto password = string_field(root, "password");
            if (!email || !password) {
                set_error(response, {400, "invalid_user", "Email and password must be strings"}); return;
            }
            auto result = service.create_user(*owner, *email, *password);
            if (const auto *failure = std::get_if<ApiError>(&result)) {
                set_error(response, *failure); return;
            }
            set_json(response, 201, user_json(std::get<UserProfile>(result)));
        });

        server->Delete(R"(/api/admin/users/([0-9a-f]{32}))",
                       [this](const httplib::Request &request, httplib::Response &response) {
            const auto owner = owner_for(request, service, response);
            if (!owner) return;
            auto result = service.delete_user(*owner, request.matches[1].str());
            if (const auto *failure = std::get_if<ApiError>(&result)) {
                set_error(response, *failure); return;
            }
            set_json(response, 200, R"({"deleted":true})");
        });

        server->Get("/api/admin/collections", [this](const httplib::Request &request,
                                                      httplib::Response &response) {
            const auto owner = owner_for(request, service, response);
            if (!owner) return;
            auto result = service.list_collections(*owner);
            if (const auto *failure = std::get_if<ApiError>(&result)) {
                set_error(response, *failure); return;
            }
            std::string json = R"({"items":[)";
            for (const auto &collection : std::get<std::vector<dockbase::CollectionRow>>(result)) {
                if (json.back() != '[') json.push_back(',');
                json.append(collection_json(collection));
            }
            set_json(response, 200, json + "]}");
        });

        server->Post("/api/admin/collections", [this](const httplib::Request &request,
                                                       httplib::Response &response) {
            const auto owner = owner_for(request, service, response);
            if (!owner) return;
            auto body = canonical_document(request, config.max_request_bytes, response);
            if (!body) return;
            auto parsed = parse_json_object(*body);
            const auto *root = yyjson_doc_get_root(parsed.get());
            if (yyjson_obj_size(root) !=
                    (yyjson_obj_get(root, "read_rule") ? 3U : 2U) ||
                !yyjson_obj_get(root, "name") ||
                !yyjson_obj_get(root, "fields")) {
                set_error(response, {400, "invalid_collection", "Expected name, fields, and optional read_rule"}); return;
            }
            const auto name = string_field(root, "name");
            const auto read_rule = yyjson_obj_get(root, "read_rule")
                                       ? string_field(root, "read_rule")
                                       : std::optional<std::string_view>("owner");
            const auto *fields = yyjson_obj_get(root, "fields");
            if (!name || !read_rule || !yyjson_is_arr(fields)) {
                set_error(response, {400, "invalid_collection", "Name and read_rule must be text; fields an array"}); return;
            }
            std::size_t size = 0;
            std::unique_ptr<char, decltype(&std::free)> encoded(yyjson_val_write(fields, 0, &size), std::free);
            if (!encoded) { set_error(response, {400, "invalid_collection", "Fields are invalid"}); return; }
            auto result = service.create_collection(*owner, *name,
                                                    std::string_view(encoded.get(), size), *read_rule);
            if (const auto *failure = std::get_if<ApiError>(&result)) {
                set_error(response, *failure); return;
            }
            set_json(response, 201, collection_json(std::get<dockbase::CollectionRow>(result)));
        });

        server->Put(R"(/api/admin/collections/([A-Za-z0-9_-]+))",
                    [this](const httplib::Request &request, httplib::Response &response) {
            const auto owner = owner_for(request, service, response);
            if (!owner) return;
            auto body = canonical_document(request, config.max_request_bytes, response);
            if (!body) return;
            auto parsed = parse_json_object(*body);
            const auto *root = yyjson_doc_get_root(parsed.get());
            const auto *fields = yyjson_obj_get(root, "fields");
            if (yyjson_obj_size(root) !=
                    (yyjson_obj_get(root, "read_rule") ? 2U : 1U) ||
                !yyjson_is_arr(fields)) {
                set_error(response, {400, "invalid_collection", "Expected fields and optional read_rule"}); return;
            }
            const auto read_rule = yyjson_obj_get(root, "read_rule")
                                       ? string_field(root, "read_rule")
                                       : std::optional<std::string_view>("owner");
            if (!read_rule) {
                set_error(response, {400, "invalid_collection", "read_rule must be text"}); return;
            }
            std::size_t size = 0;
            std::unique_ptr<char, decltype(&std::free)> encoded(yyjson_val_write(fields, 0, &size), std::free);
            if (!encoded) { set_error(response, {400, "invalid_collection", "Fields are invalid"}); return; }
            auto result = service.update_collection(*owner, request.matches[1].str(),
                                                    std::string_view(encoded.get(), size), *read_rule);
            if (const auto *failure = std::get_if<ApiError>(&result)) {
                set_error(response, *failure); return;
            }
            set_json(response, 200, collection_json(std::get<dockbase::CollectionRow>(result)));
        });

        server->Delete(R"(/api/admin/collections/([A-Za-z0-9_-]+))",
                       [this](const httplib::Request &request, httplib::Response &response) {
            const auto owner = owner_for(request, service, response);
            if (!owner) return;
            auto result = service.delete_collection(*owner, request.matches[1].str());
            if (const auto *failure = std::get_if<ApiError>(&result)) {
                set_error(response, *failure); return;
            }
            set_json(response, 200, R"({"deleted":true})");
        });

        server->Post("/api/files", [this](const httplib::Request &request,
                                          httplib::Response &response) {
            add_cors_headers(request, response, config.cors_allowed_origin);
            const auto owner = owner_for(request, service, response);
            if (!owner)
                return;
            if (request.body.size() > config.max_file_bytes) {
                set_error(response, {413, "file_too_large", "File exceeds configured size limit"});
                return;
            }
            auto result =
                service.upload_file(*owner, request.get_header_value("X-File-Name"),
                                    request.get_header_value("Content-Type"), request.body);
            if (const auto *failure = std::get_if<ApiError>(&result)) {
                set_error(response, *failure);
                return;
            }
            set_json(response, 201, file_json(std::get<StoredFileMetadata>(result)));
        });

        server->Get(R"(/api/files/([0-9a-f]{32}))", [this](const httplib::Request &request,
                                                           httplib::Response &response) {
            add_cors_headers(request, response, config.cors_allowed_origin);
            const auto owner = owner_for(request, service, response);
            if (!owner)
                return;
            auto result = service.read_file(*owner, request.matches[1].str());
            if (const auto *failure = std::get_if<ApiError>(&result)) {
                set_error(response, *failure);
                return;
            }
            auto file = std::get<StoredFile>(std::move(result));
            response.status = 200;
            response.set_content(std::move(file.contents), file.metadata.content_type);
            response.set_header("Content-Disposition",
                                "attachment; filename=\"" + file.metadata.filename + "\"");
            response.set_header("Cache-Control", "no-store");
            response.set_header("X-Content-Type-Options", "nosniff");
        });

        server->Delete(R"(/api/files/([0-9a-f]{32}))",
                       [this](const httplib::Request &request, httplib::Response &response) {
                           add_cors_headers(request, response, config.cors_allowed_origin);
                           const auto owner = owner_for(request, service, response);
                           if (!owner)
                               return;
                           auto result = service.delete_file(*owner, request.matches[1].str());
                           if (const auto *failure = std::get_if<ApiError>(&result)) {
                               set_error(response, *failure);
                               return;
                           }
                           set_json(response, 200, R"({"deleted":true})");
                       });

        server->Post(
            R"(/api/collections/([A-Za-z0-9_-]+)/records)",
            [this](const httplib::Request &request, httplib::Response &response) {
                add_cors_headers(request, response, config.cors_allowed_origin);
                const auto owner = owner_for(request, service, response);
                if (!owner)
                    return;
                auto document = canonical_document(
                    request, std::min(kMaxDocumentBytes, config.max_request_bytes), response);
                if (!document)
                    return;
                const auto collection = request.matches[1].str();
                auto result = service.create_record(*owner, collection, std::move(*document));
                if (const auto *failure = std::get_if<ApiError>(&result)) {
                    set_error(response, *failure);
                    return;
                }
                set_json(response, 201, record_json(std::get<StoredRecord>(result)));
            });

        server->Get(
            R"(/api/collections/([A-Za-z0-9_-]+)/records)",
            [this](const httplib::Request &request, httplib::Response &response) {
                add_cors_headers(request, response, config.cors_allowed_origin);
                const auto collection = request.matches[1].str();
                const auto owner = read_scope_for(request, service, config, collection, response);
                if (!owner)
                    return;
                const auto limit = query_number(request, "limit", 100, 100);
                const auto offset = query_number(request, "offset", 0, 1000000);
                const auto sort = query_sort(request);
                const bool has_filter_field = request.has_param("filter_field");
                const bool has_filter_value = request.has_param("filter_value");
                if (has_filter_field != has_filter_value ||
                    (has_filter_field &&
                     (request.get_param_value_count("filter_field") != 1 ||
                      request.get_param_value_count("filter_value") != 1))) {
                    set_error(response, {400, "invalid_filter",
                                         "Provide one filter_field and one filter_value"});
                    return;
                }
                if (!limit || !offset || *limit == 0 || !sort) {
                    set_error(response, {400, "invalid_pagination", "Invalid limit, offset, or sort"});
                    return;
                }
                std::optional<dockbase::RecordFilter> filter;
                if (has_filter_field)
                    filter = dockbase::RecordFilter{request.get_param_value("filter_field"),
                                                    request.get_param_value("filter_value")};
                auto result = service.list_records(*owner, collection, *limit, *offset, *sort,
                                                   filter);
                if (const auto *failure = std::get_if<ApiError>(&result)) {
                    set_error(response, *failure);
                    return;
                }
                auto count = service.count_records(*owner, collection, filter);
                if (const auto *failure = std::get_if<ApiError>(&count)) {
                    set_error(response, *failure);
                    return;
                }
                set_json(
                    response, 200,
                    records_json(std::get<std::vector<StoredRecord>>(result), *limit, *offset,
                                 std::get<std::size_t>(count), *sort));
            });

        server->Get(R"(/api/collections/([A-Za-z0-9_-]+)/records/([0-9a-f]{32}))",
                    [this](const httplib::Request &request, httplib::Response &response) {
                        add_cors_headers(request, response, config.cors_allowed_origin);
                        const auto collection = request.matches[1].str();
                        const auto owner =
                            read_scope_for(request, service, config, collection, response);
                        if (!owner)
                            return;
                        const auto id = request.matches[2].str();
                        auto result = service.get_record(*owner, collection, id);
                        if (const auto *failure = std::get_if<ApiError>(&result)) {
                            set_error(response, *failure);
                            return;
                        }
                        set_json(response, 200, record_json(std::get<StoredRecord>(result)));
                    });

        server->Put(
            R"(/api/collections/([A-Za-z0-9_-]+)/records/([0-9a-f]{32}))",
            [this](const httplib::Request &request, httplib::Response &response) {
                add_cors_headers(request, response, config.cors_allowed_origin);
                const auto owner = owner_for(request, service, response);
                if (!owner)
                    return;
                auto document = canonical_document(
                    request, std::min(kMaxDocumentBytes, config.max_request_bytes), response);
                if (!document)
                    return;
                const auto collection = request.matches[1].str();
                const auto id = request.matches[2].str();
                auto result = service.replace_record(*owner, collection, id, std::move(*document));
                if (const auto *failure = std::get_if<ApiError>(&result)) {
                    set_error(response, *failure);
                    return;
                }
                set_json(response, 200, record_json(std::get<StoredRecord>(result)));
            });

        server->Delete(R"(/api/collections/([A-Za-z0-9_-]+)/records/([0-9a-f]{32}))",
                       [this](const httplib::Request &request, httplib::Response &response) {
                           add_cors_headers(request, response, config.cors_allowed_origin);
                           const auto owner = owner_for(request, service, response);
                           if (!owner)
                               return;
                           const auto collection = request.matches[1].str();
                           const auto id = request.matches[2].str();
                           auto result = service.delete_record(*owner, collection, id);
                           if (const auto *failure = std::get_if<ApiError>(&result)) {
                               set_error(response, *failure);
                               return;
                           }
                           set_json(response, 200, R"({"deleted":true})");
                       });

        server->set_error_handler([this](const httplib::Request &request,
                                         httplib::Response &response) {
            add_cors_headers(request, response, config.cors_allowed_origin);
            if (response.body.empty())
                set_json(
                    response, response.status,
                    R"({"error":{"code":"request_error","message":"HTTP request could not be handled"}})");
        });
        if (!server->is_valid())
            throw std::runtime_error("HTTP route registration failed");
    }

    RecordService &service;
    ServerConfig config;
    std::unique_ptr<httplib::Server> server;
    std::mutex auth_windows_mutex;
    std::unordered_map<std::string, AuthWindow> auth_windows;

    bool allow_auth_attempt(const std::string &client) {
        constexpr std::size_t kMaxTrackedClients = 4096;
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard lock(auth_windows_mutex);
        auto found = auth_windows.find(client);
        if (found == auth_windows.end()) {
            if (auth_windows.size() >= kMaxTrackedClients) {
                const auto oldest =
                    std::min_element(auth_windows.begin(), auth_windows.end(),
                                     [](const auto &left, const auto &right) {
                                         return left.second.touched < right.second.touched;
                                     });
                auth_windows.erase(oldest);
            }
            found = auth_windows.emplace(client, AuthWindow{now, now, 0}).first;
        }
        auto &window = found->second;
        if (now - window.started >= std::chrono::minutes(1)) {
            window.started = now;
            window.requests = 0;
        }
        window.touched = now;
        if (window.requests >= config.auth_attempts_per_minute)
            return false;
        ++window.requests;
        return true;
    }
};

HttpApi::HttpApi(RecordService &service, const ServerConfig &config)
    : impl_(std::make_unique<Impl>(service, config)) {}
HttpApi::~HttpApi() = default;

bool HttpApi::bind() {
    return impl_->server->bind_to_port(impl_->config.bind_address, impl_->config.port);
}

int HttpApi::bind_to_any_port(const std::string &address) {
    return impl_->server->bind_to_any_port(address);
}

bool HttpApi::listen_after_bind() { return impl_->server->listen_after_bind(); }

void HttpApi::stop() noexcept { impl_->server->stop(); }

} // namespace dockbase::server
