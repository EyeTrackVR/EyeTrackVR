#include <system_error>
#include <vector>

#include "platform/os.hpp"
#include "platform/process.hpp"
#include "platform/shell.hpp"
#include "platform/shell_detail.hpp"

namespace etvr::shell {
namespace detail {

bool launch_browser(const std::string& url) {
    using Command = std::vector<std::string>;
    const std::vector<Command> openers =
        os::kIsMac ? std::vector<Command>{{"/usr/bin/open"}}
                   : std::vector<Command>{{"xdg-open"}, {"gio", "open"}, {"x-www-browser"}, {"firefox"}, {"google-chrome"}, {"chromium"}};
    for (const Command& opener : openers) {
        if (!process::find_executable(opener[0])) continue;
        process::SpawnOptions options;
        options.args = opener;
        options.args.push_back(url);
        options.env = process::host_environment();
        options.detached = true;
        process::spawn(options);
        return true;
    }
    return false;
}

}  // namespace detail

bool run_elevated(const std::string&, unsigned) { return false; }

void open_file(const std::filesystem::path& file, const std::string&) {
    throw std::system_error(std::make_error_code(std::errc::not_supported), file.native());
}

}  // namespace etvr::shell
