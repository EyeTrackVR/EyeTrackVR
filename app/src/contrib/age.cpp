#include "contrib/age.hpp"

#include <sodium.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <system_error>

namespace etvr::age {
namespace {

namespace fs = paths::fs;

constexpr size_t kKeyBytes = 32, kFileKeyBytes = 16, kNonceBytes = 16, kTagBytes = crypto_aead_chacha20poly1305_IETF_ABYTES;
constexpr size_t kChunk = 64 * 1024;
constexpr const char* kVersionLine = "age-encryption.org/v1\n";

using Key = std::array<uint8_t, kKeyBytes>;
using FileKey = std::array<uint8_t, kFileKeyBytes>;

// Wiped when it goes
template <class T> struct Secret {
    T bytes{};
    Secret() = default;
    Secret(const Secret&) = delete;
    Secret& operator=(const Secret&) = delete;
    ~Secret() { sodium_memzero(bytes.data(), bytes.size()); }
    uint8_t* data() { return bytes.data(); }
    const uint8_t* data() const { return bytes.data(); }
    static constexpr size_t size() { return std::tuple_size_v<T>; }
};

// ---- Bech32 (BIP 173)

constexpr std::string_view kBech32 = "qpzry9x8gf2tvdw0s3jn54khce6mua7l";

std::optional<Key> parse_recipient(std::string_view text) {
    constexpr std::string_view kPrefix = "age1";
    constexpr size_t kDataGroups = 52, kChecksumGroups = 6;  // 256 bits in groups of 5
    if (text.size() != kPrefix.size() + kDataGroups + kChecksumGroups || text.substr(0, kPrefix.size()) != kPrefix) return std::nullopt;
    uint32_t checksum = 1;
    const auto add = [&checksum](uint32_t value) {
        constexpr uint32_t kGenerator[] = {0x3b6a57b2, 0x26508e6d, 0x1ea119fa, 0x3d4233dd, 0x2a1462b3};
        const uint32_t top = checksum >> 25;
        checksum = (checksum & 0x1ffffff) << 5 ^ value;
        for (int i = 0; i < 5; ++i)
            if (top >> i & 1) checksum ^= kGenerator[i];
    };
    for (const char c : std::string_view("age")) add(static_cast<uint32_t>(c) >> 5);
    add(0);
    for (const char c : std::string_view("age")) add(static_cast<uint32_t>(c) & 31);

    Key key{};
    uint32_t bits = 0;
    int held = 0;
    size_t filled = 0;
    text.remove_prefix(kPrefix.size());
    for (size_t i = 0; i < text.size(); ++i) {
        const size_t value = kBech32.find(text[i]);
        if (value == std::string_view::npos) return std::nullopt;
        add(static_cast<uint32_t>(value));
        if (i >= kDataGroups) continue;
        bits = (bits << 5 | static_cast<uint32_t>(value)) & 0xFFF;
        held += 5;
        if (held >= 8) {
            held -= 8;
            key[filled++] = static_cast<uint8_t>(bits >> held);
        }
    }
    // The last group has four bits of padding, which must be 0
    if (checksum != 1 || (bits & 0xF) != 0) return std::nullopt;
    return key;
}

// ---- The header

std::string base64(const uint8_t* data, size_t size) {
    std::string out(sodium_base64_encoded_len(size, sodium_base64_VARIANT_ORIGINAL_NO_PADDING), '\0');
    sodium_bin2base64(out.data(), out.size(), data, size, sodium_base64_VARIANT_ORIGINAL_NO_PADDING);
    out.pop_back();  // the NUL
    return out;
}

void hmac(const uint8_t* key, size_t key_size, std::initializer_list<std::string_view> message, uint8_t* out) {
    crypto_auth_hmacsha256_state state;
    crypto_auth_hmacsha256_init(&state, key, key_size);
    for (const std::string_view part : message)
        crypto_auth_hmacsha256_update(&state, reinterpret_cast<const uint8_t*>(part.data()), part.size());
    crypto_auth_hmacsha256_final(&state, out);
    sodium_memzero(&state, sizeof state);
}

std::string_view view(const uint8_t* data, size_t size) { return {reinterpret_cast<const char*>(data), size}; }

// HKDF-SHA-256 for one block. By hand, as Ubuntu 22.04's libsodium has none
void derive(const uint8_t* secret, size_t secret_size, std::string_view salt, std::string_view info, Secret<Key>& out) {
    Secret<Key> extracted;
    hmac(reinterpret_cast<const uint8_t*>(salt.data()), salt.size(), {view(secret, secret_size)}, extracted.data());
    hmac(extracted.data(), extracted.size(), {info, std::string_view("\x01", 1)}, out.data());
}

std::string stanza(const FileKey& file_key, const Key& recipient) {
    Secret<Key> ephemeral, shared, wrap;
    std::array<uint8_t, 2 * kKeyBytes> salt;  // the share, then the recipient
    randombytes_buf(ephemeral.data(), ephemeral.size());
    crypto_scalarmult_base(salt.data(), ephemeral.data());
    std::copy(recipient.begin(), recipient.end(), salt.begin() + kKeyBytes);
    if (crypto_scalarmult(shared.data(), ephemeral.data(), recipient.data()) != 0) throw std::invalid_argument("Invalid age recipient");
    derive(shared.data(), shared.size(), view(salt.data(), salt.size()), "age-encryption.org/v1/X25519", wrap);
    constexpr uint8_t kNoNonce[crypto_aead_chacha20poly1305_IETF_NPUBBYTES] = {};
    std::array<uint8_t, kFileKeyBytes + kTagBytes> body;
    crypto_aead_chacha20poly1305_ietf_encrypt(body.data(), nullptr, file_key.data(), file_key.size(), nullptr, 0, nullptr, kNoNonce,
                                              wrap.data());
    return "-> X25519 " + base64(salt.data(), kKeyBytes) + "\n" + base64(body.data(), body.size()) + "\n";
}

std::string header(const FileKey& file_key, const std::vector<Key>& recipients) {
    std::string text = kVersionLine;
    for (const Key& recipient : recipients) text += stanza(file_key, recipient);
    text += "---";
    Secret<Key> key;
    Key mac;
    derive(file_key.data(), file_key.size(), "", "header", key);
    hmac(key.data(), key.size(), {text}, mac.data());
    return text + " " + base64(mac.data(), mac.size()) + "\n";
}

[[noreturn]] void fail(const char* what, const fs::path& path) {
    throw fs::filesystem_error(what, path, std::make_error_code(std::errc::io_error));
}

}  // namespace

bool is_recipient(std::string_view text) { return parse_recipient(text).has_value(); }

void encrypt_file(const fs::path& source, const fs::path& destination, const std::vector<std::string>& recipients,
                  const std::function<void()>& check) {
    if (sodium_init() < 0) throw std::runtime_error("libsodium could not start");
    std::vector<Key> keys;
    for (const std::string& recipient : recipients) {
        const auto key = parse_recipient(recipient);
        if (!key) throw std::invalid_argument("Invalid age recipient");
        keys.push_back(*key);
    }
    if (keys.empty()) throw std::invalid_argument("No age recipients");

    std::ifstream in(source, std::ios::binary);
    if (!in) fail("cannot read", source);
    std::ofstream out(destination, std::ios::binary | std::ios::trunc);
    if (!out) fail("cannot write", destination);
    const auto write = [&](const void* data, size_t size) {
        if (!out.write(static_cast<const char*>(data), static_cast<std::streamsize>(size))) fail("cannot write", destination);
    };

    Secret<FileKey> file_key;
    randombytes_buf(file_key.data(), file_key.size());
    const std::string head = header(file_key.bytes, keys);
    write(head.data(), head.size());
    std::array<uint8_t, kNonceBytes> salt;
    randombytes_buf(salt.data(), salt.size());
    write(salt.data(), salt.size());
    Secret<Key> payload_key;
    derive(file_key.data(), file_key.size(), view(salt.data(), salt.size()), "payload", payload_key);

    // STREAM: an 11-byte big-endian chunk number, then 1 for the last chunk. Only an empty file has an empty chunk
    std::array<uint8_t, crypto_aead_chacha20poly1305_IETF_NPUBBYTES> nonce{};
    std::vector<uint8_t> chunk(kChunk + kTagBytes), ahead(kChunk + kTagBytes);
    const auto read = [&](std::vector<uint8_t>& buffer) {
        in.read(reinterpret_cast<char*>(buffer.data()), kChunk);
        if (in.bad()) fail("cannot read", source);
        return static_cast<size_t>(in.gcount());
    };
    size_t size = read(chunk);
    for (bool last = false; !last;) {
        if (check) check();
        const size_t next = size == kChunk ? read(ahead) : 0;
        last = next == 0;
        nonce.back() = last ? 1 : 0;
        crypto_aead_chacha20poly1305_ietf_encrypt(chunk.data(), nullptr, chunk.data(), size, nullptr, 0, nullptr, nonce.data(),
                                                  payload_key.data());
        write(chunk.data(), size + kTagBytes);
        for (size_t i = nonce.size() - 1; i-- > 0 && ++nonce[i] == 0;) {}
        chunk.swap(ahead);
        size = next;
    }
    out.close();
    if (!out) fail("cannot write", destination);
}

}  // namespace etvr::age
