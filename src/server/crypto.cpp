#include "server/crypto.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include <array>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace dockbase::server::crypto {
namespace {

constexpr char kHex[] = "0123456789abcdef";
constexpr std::uint64_t kScryptN = 1U << 14U;
constexpr std::uint64_t kScryptR = 8;
constexpr std::uint64_t kScryptP = 1;
constexpr std::uint64_t kScryptMaxMemory = std::uint64_t{64} * 1024U * 1024U;
constexpr std::size_t kVerifierBytes = 32;

int nibble(char value) {
    if (value >= '0' && value <= '9')
        return value - '0';
    if (value >= 'a' && value <= 'f')
        return value - 'a' + 10;
    return -1;
}

std::vector<unsigned char> decode_hex(std::string_view value) {
    if (value.empty() || value.size() % 2 != 0)
        return {};
    std::vector<unsigned char> output(value.size() / 2);
    for (std::size_t i = 0; i < output.size(); ++i) {
        const auto high = nibble(value[i * 2]);
        const auto low = nibble(value[i * 2 + 1]);
        if (high < 0 || low < 0)
            return {};
        output[i] = static_cast<unsigned char>((high << 4) | low);
    }
    return output;
}

std::string encode_hex(const unsigned char *bytes, std::size_t size) {
    std::string output(size * 2, '0');
    for (std::size_t i = 0; i < size; ++i) {
        output[i * 2] = kHex[bytes[i] >> 4U];
        output[i * 2 + 1] = kHex[bytes[i] & 0x0fU];
    }
    return output;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
std::array<unsigned char, kVerifierBytes> derive(std::string_view password,
                                                 std::string_view salt_hex) {
    const auto salt = decode_hex(salt_hex);
    if (salt.size() != 16)
        throw std::invalid_argument("Password salt is malformed");
    std::array<unsigned char, kVerifierBytes> output{};
    if (EVP_PBE_scrypt(password.data(), password.size(), salt.data(), salt.size(), kScryptN,
                       kScryptR, kScryptP, kScryptMaxMemory, output.data(), output.size()) != 1)
        throw std::runtime_error("OpenSSL scrypt password derivation failed");
    return output;
}

} // namespace

std::string random_hex(std::size_t bytes) {
    if (bytes == 0 || bytes > 1024)
        throw std::invalid_argument("Invalid random byte count");
    std::vector<unsigned char> value(bytes);
    if (RAND_bytes(value.data(), static_cast<int>(value.size())) != 1)
        throw std::runtime_error("OpenSSL secure random generation failed");
    return encode_hex(value.data(), value.size());
}

std::string password_verifier(std::string_view password, std::string_view salt_hex) {
    const auto value = derive(password, salt_hex);
    return encode_hex(value.data(), value.size());
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
bool verify_password(std::string_view password, std::string_view salt_hex,
                     std::string_view verifier_hex) {
    const auto expected = decode_hex(verifier_hex);
    if (expected.size() != kVerifierBytes)
        return false;
    const auto actual = derive(password, salt_hex);
    return CRYPTO_memcmp(expected.data(), actual.data(), actual.size()) == 0;
}

std::string token_digest(std::string_view token) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int length = 0;
    if (EVP_Digest(token.data(), token.size(), digest.data(), &length, EVP_sha256(), nullptr) != 1)
        throw std::runtime_error("OpenSSL token digest failed");
    return encode_hex(digest.data(), length);
}

std::string sha256_hex(std::string_view contents) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int length = 0;
    if (EVP_Digest(contents.data(), contents.size(), digest.data(), &length, EVP_sha256(),
                   nullptr) != 1)
        throw std::runtime_error("OpenSSL SHA-256 failed");
    return encode_hex(digest.data(), length);
}

} // namespace dockbase::server::crypto
