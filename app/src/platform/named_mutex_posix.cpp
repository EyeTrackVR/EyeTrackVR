#include "platform/named_mutex.hpp"

namespace etvr {

bool NamedMutex::acquire() { return false; }
void NamedMutex::release() {}
std::optional<bool> NamedMutex::exists(const std::string&) { return std::nullopt; }

}  // namespace etvr
