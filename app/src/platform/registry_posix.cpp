#include <system_error>

#include "platform/registry.hpp"

namespace etvr {
namespace {

class NoRegistry final : public Registry {
public:
    std::optional<RegistryValue> get(Root, const std::string&, const std::string&) const override { return std::nullopt; }
    std::vector<std::pair<std::string, RegistryValue>> values(Root, const std::string&) const override { return {}; }
    void set_dword(const std::string&, const std::string&, uint32_t) override { fail(); }
    void set_string(const std::string&, const std::string&, const std::string&) override { fail(); }
    void remove(const std::string&, const std::string&) override { fail(); }

private:
    [[noreturn]] static void fail() { throw std::system_error(std::make_error_code(std::errc::not_supported), "registry"); }
};

}  // namespace

Registry& system_registry() {
    static NoRegistry registry;
    return registry;
}

}  // namespace etvr
