// Opens an age file with an X25519 identity, checking every authentication tag. Only the tests can decrypt
#pragma once
#include <sodium.h>

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace age_test {

using Bytes = std::vector<uint8_t>;

inline void require(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}

// The key in "AGE-SECRET-KEY-1...", without a look at its checksum
inline Bytes parse_identity(std::string_view text) {
    constexpr std::string_view kLetters = "QPZRY9X8GF2TVDW0S3JN54KHCE6MUA7L", kPrefix = "AGE-SECRET-KEY-1";
    require(text.substr(0, kPrefix.size()) == kPrefix && text.size() == kPrefix.size() + 58, "identity");
    Bytes key;
    uint32_t bits = 0;
    int held = 0;
    for (const char c : text.substr(kPrefix.size(), 52)) {
        bits = bits << 5 | static_cast<uint32_t>(kLetters.find(c));
        if ((held += 5) >= 8) key.push_back(static_cast<uint8_t>(bits >> (held -= 8)));
    }
    return key;
}

inline Bytes hmac(const Bytes& key, std::string_view message) {
    Bytes out(crypto_auth_hmacsha256_BYTES);
    crypto_auth_hmacsha256_state state;
    crypto_auth_hmacsha256_init(&state, key.data(), key.size());
    crypto_auth_hmacsha256_update(&state, reinterpret_cast<const uint8_t*>(message.data()), message.size());
    crypto_auth_hmacsha256_final(&state, out.data());
    return out;
}
inline Bytes hkdf(const Bytes& secret, const Bytes& salt, const std::string& info) {
    return hmac(hmac(salt, {reinterpret_cast<const char*>(secret.data()), secret.size()}), info + '\x01');
}

inline Bytes unbase64(std::string_view text) {
    Bytes out(text.size());
    size_t size = 0;
    require(sodium_base642bin(out.data(), out.size(), text.data(), text.size(), nullptr, &size, nullptr,
                              sodium_base64_VARIANT_ORIGINAL_NO_PADDING) == 0,
            "base64");
    out.resize(size);
    return out;
}

inline Bytes open(const Bytes& key, const Bytes& nonce, const uint8_t* data, size_t size) {
    require(size >= 16, "too short");
    Bytes out(size - 16);
    require(crypto_aead_chacha20poly1305_ietf_decrypt(out.data(), nullptr, nullptr, data, size, nullptr, 0, nonce.data(), key.data()) == 0,
            "authentication");
    return out;
}

inline std::string decrypt(const std::string& file, std::string_view identity) {
    require(sodium_init() >= 0, "libsodium");
    const Bytes secret = parse_identity(identity);
    Bytes own(32);
    crypto_scalarmult_base(own.data(), secret.data());

    size_t at = 0;
    const auto line = [&] {
        const size_t end = file.find('\n', at);
        require(end != std::string::npos, "header");
        const std::string text = file.substr(at, end - at);
        at = end + 1;
        return text;
    };
    require(line() == "age-encryption.org/v1", "version");
    Bytes file_key;
    std::string head = line();
    for (; head.rfind("-> ", 0) == 0; head = line()) {
        std::string body, part;
        do body += part = line();
        while (part.size() == 64);
        if (head.rfind("-> X25519 ", 0) != 0) continue;
        const Bytes share = unbase64(std::string_view(head).substr(10)), wrapped = unbase64(body);
        Bytes shared(32), salt = share;
        salt.insert(salt.end(), own.begin(), own.end());
        require(share.size() == 32 && crypto_scalarmult(shared.data(), secret.data(), share.data()) == 0, "share");
        try {
            file_key = open(hkdf(shared, salt, "age-encryption.org/v1/X25519"), Bytes(12), wrapped.data(), wrapped.size());
        } catch (const std::runtime_error&) {  // another recipient's
        }
    }
    require(!file_key.empty(), "not a recipient");
    require(head.rfind("--- ", 0) == 0, "header end");
    const std::string covered = file.substr(0, at - head.size() - 1 + 3);
    require(unbase64(std::string_view(head).substr(4)) == hmac(hkdf(file_key, {}, "header"), covered), "header tag");

    require(file.size() >= at + 16, "nonce");
    const auto* bytes = reinterpret_cast<const uint8_t*>(file.data());
    const Bytes key = hkdf(file_key, Bytes(bytes + at, bytes + at + 16), "payload");
    at += 16;
    std::string plain;
    for (uint64_t number = 0;; ++number) {
        const size_t size = std::min<size_t>(file.size() - at, 65536 + 16);
        const bool last = at + size == file.size();
        Bytes nonce(12);
        for (int i = 0; i < 8; ++i) nonce[static_cast<size_t>(10 - i)] = static_cast<uint8_t>(number >> (8 * i));
        nonce[11] = last;
        const Bytes chunk = open(key, nonce, bytes + at, size);
        require(!chunk.empty() || number == 0, "empty chunk");
        plain.append(chunk.begin(), chunk.end());
        at += size;
        if (last) return plain;
    }
}

}  // namespace age_test
