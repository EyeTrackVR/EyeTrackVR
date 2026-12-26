// The human check before an upload, in an app-owned browser window that runs in a process of its own
// (contributions/verification.py). The two processes talk over a loopback TCP connection
#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json_fwd.hpp>

#include "contrib/client.hpp"
#include "core/sync.hpp"
#include "platform/process.hpp"
#include "platform/webview.hpp"

namespace etvr::contrib {

// The helper is this app started as: EyeTrackVR --contribution-verification <service> <port> <nonce>
inline constexpr const char* kVerificationFlag = "--contribution-verification";

// The token (1 to 2048 characters) of a helper's reply with the right nonce; nullopt for anything else. Never throws
std::optional<std::string> verified_reply(const nlohmann::json& reply, std::string_view nonce);

// The helper's exit code when this Linux system has no browser engine yet (webview::NoEngine)
inline constexpr int kNoEngineExit = 3;
// Downloads webview::engine_release() for this computer. False when there is none for it
using EngineInstaller = std::function<bool(const Event& cancel, const std::function<void(uint64_t done, uint64_t total)>& progress)>;
bool install_verification_engine(const Event& cancel, const std::function<void(uint64_t done, uint64_t total)>& progress);

// The app's side: starts the helper and blocks until the user has passed the check. The helper is gone when it returns.
// When it finds no browser engine, one is downloaded first; progress hears about that only.
// Throws Paused once cancel is set or after 5 minutes, Error when the window closed or could not start. Not on the UI thread
std::string verify_in_app(const std::string& service, const Event& cancel, const ProgressCallback& progress = {},
                          const process::Spawner& spawn = process::spawn,
                          const EngineInstaller& install = install_verification_engine);

// The helper's side: shows <service>/challenge?embedded=1 and sends the token to the port, then ends. It closes when the page
// leaves that address and after 5 minutes. Call it first thing in main(), on the main thread, before anything else starts.
// Returns the process's exit code
int run_verification_helper(const std::string& service, const std::string& port, const std::string& nonce);

// What the helper does with its window, on the webview's worker thread
void collect_token(webview::Window& window, const std::string& expected_url, uint16_t port, const std::string& nonce);

}  // namespace etvr::contrib
