#include "platform/shell.hpp"

#include <algorithm>
#include <string_view>

#include "core/ascii.hpp"
#include "core/log.hpp"
#include "platform/shell_detail.hpp"

namespace etvr::shell {
namespace {
const log::Logger logger("shell");
}

bool is_web_address(std::string_view url) {
    const auto starts = [&](std::string_view scheme) {
        return url.size() > scheme.size() && ascii::equals(url.substr(0, scheme.size()), scheme);
    };
    return starts("http://") || starts("https://");
}

bool open_url(const std::string& url) {
    // Only a web address, never a file or a program; and nothing a command line could split
    const bool plain = std::none_of(url.begin(), url.end(), [](char c) { return static_cast<unsigned char>(c) <= ' ' || c == '"' || c == 0x7f; });
    if (!plain || !is_web_address(url)) {
        logger.warning("Refused to open an address that is not a web page");
        return false;
    }
    try {
        return detail::launch_browser(url);
    } catch (const std::exception& e) {
        logger.warning("Could not open the browser: {}", e.what());
        return false;
    }
}

}  // namespace etvr::shell
