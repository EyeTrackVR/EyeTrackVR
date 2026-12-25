// The Windows registry, behind an interface so tests can run without it (winreg)
#pragma once
#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace etvr {

// monostate: a value of another type. Integers are DWORD or QWORD, strings REG_SZ or REG_EXPAND_SZ (not expanded)
using RegistryValue = std::variant<std::monostate, int64_t, std::string>;

class Registry {
public:
    enum class Root { CurrentUser, LocalMachine };  // LocalMachine: always the 64-bit view

    virtual ~Registry() = default;
    // Names and texts are UTF-8. nullopt when the key or value is missing or can't be read
    virtual std::optional<RegistryValue> get(Root root, const std::string& key, const std::string& name) const = 0;
    // Every value of a key in registry order; empty when the key can't be read
    virtual std::vector<std::pair<std::string, RegistryValue>> values(Root root, const std::string& key) const = 0;
    // REG_DWORD and REG_SZ under the current user; the key is made when missing. Throw std::system_error
    virtual void set_dword(const std::string& key, const std::string& name, uint32_t value) = 0;
    virtual void set_string(const std::string& key, const std::string& name, const std::string& value) = 0;
    // Deletes a value of the current user; a missing one is fine. Throws std::system_error
    virtual void remove(const std::string& key, const std::string& name) = 0;

    std::optional<std::string> get_string(Root root, const std::string& key, const std::string& name) const {
        const auto value = get(root, key, name);
        const auto* text = value ? std::get_if<std::string>(&*value) : nullptr;
        return text ? std::optional(*text) : std::nullopt;
    }
    std::optional<int64_t> get_int(Root root, const std::string& key, const std::string& name) const {
        const auto value = get(root, key, name);
        const auto* number = value ? std::get_if<int64_t>(&*value) : nullptr;
        return number ? std::optional(*number) : std::nullopt;
    }
};

// This PC's, any thread. On other systems it is empty and writing throws
Registry& system_registry();

// For tests, on any OS. One thread
class MemoryRegistry final : public Registry {
public:
    std::map<std::pair<Root, std::string>, std::vector<std::pair<std::string, RegistryValue>>> keys;

    std::optional<RegistryValue> get(Root root, const std::string& key, const std::string& name) const override {
        for (const auto& [n, value] : values(root, key)) {
            if (n == name) return value;
        }
        return std::nullopt;
    }
    std::vector<std::pair<std::string, RegistryValue>> values(Root root, const std::string& key) const override {
        const auto found = keys.find({root, key});
        return found == keys.end() ? std::vector<std::pair<std::string, RegistryValue>>{} : found->second;
    }
    void set_dword(const std::string& key, const std::string& name, uint32_t value) override { set(key, name, int64_t{value}); }
    void set_string(const std::string& key, const std::string& name, const std::string& value) override { set(key, name, value); }
    void remove(const std::string& key, const std::string& name) override {
        auto& all = keys[{Root::CurrentUser, key}];
        all.erase(std::remove_if(all.begin(), all.end(), [&](const auto& v) { return v.first == name; }), all.end());
    }

private:
    void set(const std::string& key, const std::string& name, RegistryValue value) {
        auto& all = keys[{Root::CurrentUser, key}];
        const auto found = std::find_if(all.begin(), all.end(), [&](const auto& v) { return v.first == name; });
        if (found == all.end()) {
            all.emplace_back(name, std::move(value));
        } else {
            found->second = std::move(value);
        }
    }
};

}  // namespace etvr
