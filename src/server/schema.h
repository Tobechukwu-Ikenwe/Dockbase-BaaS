#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace dockbase::server {

// Fields are [{"name":"title","type":"text","required":true}, ...].
// Returns a human-readable validation error, or nullopt when valid.
[[nodiscard]] std::optional<std::string> validate_field_definitions(std::string_view fields_json);
[[nodiscard]] std::optional<std::string> validate_record_fields(std::string_view fields_json,
                                                                 std::string_view document_json);
[[nodiscard]] std::optional<std::string> validate_record_filter(std::string_view fields_json,
                                                                 std::string_view field,
                                                                 std::string_view value_json);

} // namespace dockbase::server
