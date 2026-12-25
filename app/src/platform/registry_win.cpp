#include "platform/win_util.hpp"

#include <cstring>

#include "platform/registry.hpp"

namespace etvr {
namespace {

struct KeyCloser {
    using pointer = HKEY;
    void operator()(HKEY key) const { RegCloseKey(key); }
};
using Key = std::unique_ptr<HKEY, KeyCloser>;

void check(LSTATUS status, const std::string& what) {
    if (status != ERROR_SUCCESS) throw std::system_error(win::error_code(static_cast<DWORD>(status)), what);
}

Key open(Registry::Root root, const std::string& path) {
    const bool machine = root == Registry::Root::LocalMachine;
    HKEY key = nullptr;
    const REGSAM access = KEY_READ | (machine ? KEY_WOW64_64KEY : 0);
    RegOpenKeyExW(machine ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER, win::wide(path).c_str(), 0, access, &key);
    return Key(key);
}

RegistryValue decode(DWORD type, const std::vector<BYTE>& data, DWORD size) {
    switch (type) {
        case REG_DWORD: {
            uint32_t value = 0;
            std::memcpy(&value, data.data(), std::min<size_t>(size, sizeof(value)));
            return int64_t{value};
        }
        case REG_QWORD: {
            int64_t value = 0;
            std::memcpy(&value, data.data(), std::min<size_t>(size, sizeof(value)));
            return value;
        }
        case REG_SZ:
        case REG_EXPAND_SZ: {
            std::wstring text(size / sizeof(wchar_t), L'\0');
            std::memcpy(text.data(), data.data(), text.size() * sizeof(wchar_t));
            return win::utf8(text.substr(0, text.find(L'\0')));  // stored with its end, or without
        }
        default:
            return std::monostate{};
    }
}

class SystemRegistry final : public Registry {
public:
    std::optional<RegistryValue> get(Root root, const std::string& key, const std::string& name) const override {
        const Key opened = open(root, key);
        if (!opened) return std::nullopt;
        const std::wstring value = win::wide(name);
        std::vector<BYTE> data(512);
        for (;;) {
            DWORD type = 0, size = static_cast<DWORD>(data.size());
            const LSTATUS status = RegQueryValueExW(opened.get(), value.c_str(), nullptr, &type, data.data(), &size);
            if (status == ERROR_SUCCESS) return decode(type, data, size);
            if (status != ERROR_MORE_DATA) return std::nullopt;
            data.resize(std::max<size_t>(size, data.size() * 2));
        }
    }

    std::vector<std::pair<std::string, RegistryValue>> values(Root root, const std::string& key) const override {
        std::vector<std::pair<std::string, RegistryValue>> all;
        const Key opened = open(root, key);
        if (!opened) return all;
        std::wstring name(16384, L'\0');  // the longest a name can be
        std::vector<BYTE> data(4096);
        for (DWORD index = 0;;) {
            DWORD type = 0, name_size = static_cast<DWORD>(name.size()), size = static_cast<DWORD>(data.size());
            const LSTATUS status = RegEnumValueW(opened.get(), index, name.data(), &name_size, nullptr, &type, data.data(), &size);
            if (status == ERROR_MORE_DATA) {
                data.resize(std::max<size_t>(size, data.size() * 2));
                continue;
            }
            if (status != ERROR_SUCCESS) return all;
            all.emplace_back(win::utf8(std::wstring_view(name).substr(0, name_size)), decode(type, data, size));
            ++index;
        }
    }

    void set_dword(const std::string& key, const std::string& name, uint32_t value) override {
        set(key, name, REG_DWORD, &value, sizeof(value));
    }
    void set_string(const std::string& key, const std::string& name, const std::string& value) override {
        const std::wstring text = win::wide(value);
        set(key, name, REG_SZ, text.c_str(), (text.size() + 1) * sizeof(wchar_t));
    }
    void remove(const std::string& key, const std::string& name) override {
        HKEY opened = nullptr;
        const LSTATUS status = RegOpenKeyExW(HKEY_CURRENT_USER, win::wide(key).c_str(), 0, KEY_SET_VALUE, &opened);
        if (status == ERROR_FILE_NOT_FOUND) return;
        check(status, key);
        const LSTATUS deleted = RegDeleteValueW(Key(opened).get(), win::wide(name).c_str());
        if (deleted != ERROR_FILE_NOT_FOUND) check(deleted, name);
    }

private:
    static void set(const std::string& key, const std::string& name, DWORD type, const void* data, size_t size) {
        HKEY opened = nullptr;
        check(RegCreateKeyExW(HKEY_CURRENT_USER, win::wide(key).c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &opened, nullptr), key);
        check(RegSetValueExW(Key(opened).get(), win::wide(name).c_str(), 0, type, static_cast<const BYTE*>(data), static_cast<DWORD>(size)),
              name);
    }
};

}  // namespace

Registry& system_registry() {
    static SystemRegistry registry;
    return registry;
}

}  // namespace etvr
