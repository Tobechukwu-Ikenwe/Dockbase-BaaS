#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace dockbase::server::crypto {

[[nodiscard]] std::string random_hex(std::size_t bytes);
[[nodiscard]] std::string password_verifier(std::string_view password, std::string_view salt_hex);
[[nodiscard]] bool verify_password(std::string_view password, std::string_view salt_hex,
                                   std::string_view verifier_hex);
[[nodiscard]] std::string token_digest(std::string_view token);
[[nodiscard]] std::string sha256_hex(std::string_view contents);

} // namespace dockbase::server::crypto
