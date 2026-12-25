#include "platform/http_proxy.hpp"

namespace etvr::http {

// Linux keeps no settings of its own besides the environment
ProxySettings system_proxies() { return {}; }

}  // namespace etvr::http
