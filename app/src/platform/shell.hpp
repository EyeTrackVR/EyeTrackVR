// Handing work to the desktop: the browser, an installer, an administrator prompt
#pragma once
#include <filesystem>
#include <string>
#include <string_view>

namespace etvr::shell {

bool is_web_address(std::string_view url);  // http or https

// Opens an http or https address in the default browser. False when refused or when no browser starts. Doesn't wait
bool open_url(const std::string& url);

// Windows: runs cmd.exe hidden with these arguments as administrator (one UAC prompt) and waits up to timeout_ms for it.
// False when declined, and always on other systems. Blocks: call it from a worker thread
bool run_elevated(const std::string& cmd_arguments, unsigned timeout_ms = 60'000);

// Windows: opens a file as Explorer would, with arguments (os.startfile), for a downloaded installer. Returns once Windows
// has checked the file and the user has answered its prompt, so never on the UI thread; initialises COM for the call.
// Throws std::system_error on failure (std::errc::operation_canceled: the user declined) and on other systems
void open_file(const std::filesystem::path& file, const std::string& arguments = "");

}  // namespace etvr::shell
