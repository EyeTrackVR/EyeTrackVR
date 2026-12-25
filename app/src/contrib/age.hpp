// age v1 file encryption to X25519 recipients (age-encryption.org/v1), readable by age, rage and pyrage.
// The app can only encrypt: decryption and private keys exist in the tests alone
#pragma once
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "core/paths.hpp"

namespace etvr::age {

// "age1...": Bech32 with a valid checksum around a 32-byte key
bool is_recipient(std::string_view text);

// Streams source into destination (replaced if it exists) in 64 KiB chunks, so any size takes constant memory.
// Throws std::invalid_argument without recipients or for a malformed one, std::filesystem::filesystem_error on I/O.
// check is called for every chunk; what it throws ends the work and leaves an incomplete destination
void encrypt_file(const paths::fs::path& source, const paths::fs::path& destination, const std::vector<std::string>& recipients,
                  const std::function<void()>& check = {});

}  // namespace etvr::age
