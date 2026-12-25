#include "contrib/verification.hpp"

#include <sodium.h>

#include <algorithm>
#include <charconv>
#include <exception>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <typeinfo>
#include <utility>

#include "contrib/client.hpp"
#include "contrib/errors.hpp"
#include "core/clock.hpp"
#include "core/i18n.hpp"
#include "core/log.hpp"
#include "platform/net.hpp"
#include "platform/os.hpp"
#include "platform/private_files.hpp"
#include "platform/webview_engine.hpp"

namespace etvr::contrib {
namespace {

const log::Logger logger("verification");

constexpr double kLimitS = 300, kPollS = 0.25, kReplyS = 1, kConnectS = 3, kStopS = 3;
constexpr size_t kMaxReply = 4096, kMaxToken = 2048;
constexpr uint32_t kBackground = 0x211f27;  // the dark theme's text_bg: the helper doesn't read the settings

// One line of at most kMaxReply bytes; "" for anything longer
std::string read_reply(net::TcpSocket& connection) {
    std::string raw;
    while (raw.find('\n') == std::string::npos && raw.size() <= kMaxReply) {
        const std::string part = connection.read_some(kMaxReply + 1 - raw.size(), kReplyS);
        if (part.empty()) break;
        raw += part;
    }
    return raw.size() > kMaxReply ? "" : raw;
}

// The helper has no log of its own. Its own warnings hold no page data; what its libraries print might
void log_warnings(const std::filesystem::path& output) {
    constexpr std::string_view kStart = "[WARNING] ";
    std::ifstream file(output);
    for (std::string line; std::getline(file, line);) {
        if (line.compare(0, kStart.size(), kStart) == 0) logger.warning("Verification window: {}", line.substr(kStart.size()));
    }
}

// Throws Paused, Error or filesystem_error
void prepare_engine(const EngineInstaller& install, const Event& cancel, const ProgressCallback& progress) {
    logger.info("No WebKitGTK here: downloading a browser for the verification window");
    int shown = -1;
    try {
        const bool there = install(cancel, [&](uint64_t done, uint64_t total) {
            const int percent = static_cast<int>(done * 100 / std::max<uint64_t>(total, 1));
            if (progress && percent != std::exchange(shown, percent))
                progress(tr("update.downloading", {{"percent", std::to_string(percent)}}), 0, 0);  // the text has the percentage
        });
        if (!there) throw Error(tr("contributions_service.verification_failed"));
    } catch (const http::Error& error) {
        if (error.kind == http::ErrorKind::Cancelled) throw Paused(tr("contributions_service.verification_cancelled"));
        logger.warning("Verification browser: {}", error.what());
        throw Error(tr("dfr.setup_download_failed"));
    } catch (const webview::BadEngine& error) {
        logger.warning("Verification browser: {}", error.what());
        throw Error(tr("dfr.setup_bad_download"));
    }
    if (progress) progress(tr("contributions_service.progress_verify"), 0, 0);
}

}  // namespace

bool install_verification_engine(const Event& cancel, const std::function<void(uint64_t done, uint64_t total)>& progress) {
    const auto release = webview::engine_release(os::machine());
    if (!os::kIsLinux || !release) return false;
    webview::install_engine(*release, webview::engine_home(), cancel, progress);
    return true;
}

std::optional<std::string> verified_reply(const nlohmann::json& reply, std::string_view nonce) {
    if (!reply.is_object()) return std::nullopt;
    const auto text = [&](const char* name) {
        const auto field = reply.find(name);
        return field != reply.end() && field->is_string() ? field->get<std::string>() : std::string();
    };
    const std::string received = text("nonce");
    std::string token = text("token");
    if (nonce.empty() || received.size() != nonce.size() || sodium_memcmp(received.data(), nonce.data(), nonce.size()) != 0) return std::nullopt;
    if (token.empty() || token.size() > kMaxToken) return std::nullopt;
    return token;
}

std::string verify_in_app(const std::string& service, const Event& cancel, const ProgressCallback& progress, const process::Spawner& spawn,
                          const EngineInstaller& install) {
    if (sodium_init() < 0) throw Error("libsodium could not start");
    const std::string address = service_origin(service);
    uint8_t random[32];
    randombytes_buf(random, sizeof random);
    char nonce[sodium_base64_ENCODED_LEN(sizeof random, sodium_base64_VARIANT_URLSAFE_NO_PADDING)];
    sodium_bin2base64(nonce, sizeof nonce, random, sizeof random, sodium_base64_VARIANT_URLSAFE_NO_PADDING);

    net::TcpListener listener(net::kLoopback, 0, 4);
    process::SpawnOptions options;
    options.args = process::self_command({kVerificationFlag, address, std::to_string(listener.port()), nonce});
    std::optional<private_files::TempDir> folder;
    if (os::kIsLinux) options.output_file = folder.emplace("etvr-verify-").path() / "output";
    const auto start = [&] {
        try {
            return spawn(options);
        } catch (const std::system_error& error) {
            logger.warning("Verification window could not start: {}", error.code().message());
            throw Error(tr("contributions_service.verification_failed"));
        }
    };
    std::shared_ptr<process::Child> helper = start();
    struct Stop {
        const std::shared_ptr<process::Child>& child;
        const std::filesystem::path& output;
        ~Stop() {
            process::stop(*child, kStopS);
            if (!output.empty()) log_warnings(output);
        }
    } const stop{helper, options.output_file};

    bool prepared = false;
    double until = now_s() + kLimitS;
    while (now_s() < until) {
        if (cancel.is_set()) throw Paused(tr("contributions_service.verification_cancelled"));
        std::optional<net::TcpSocket> connection = listener.accept(kPollS);
        if (!connection) {
            if (const std::optional<int> code = helper->poll()) {
                if (code == kNoEngineExit && !std::exchange(prepared, true)) {
                    prepare_engine(install, cancel, progress);
                    helper = start();
                    until = now_s() + kLimitS;
                    continue;
                }
                logger.warning("Verification window exited before verifying: {}", process::exit_reason(*code));
                throw Error(tr("contributions_service.verification_failed"));
            }
            continue;
        }
        try {
            const auto reply = nlohmann::json::parse(read_reply(*connection), nullptr, false);
            if (const auto token = verified_reply(reply, nonce)) return *token;
        } catch (const std::system_error&) {  // some other program on this computer
        }
    }
    throw Paused(tr("contributions_service.verification_timed_out"));
}

int run_verification_helper(const std::string& service, const std::string& port, const std::string& nonce) {
    try {
        uint16_t number = 0;
        const char* end = port.data() + port.size();
        if (const auto [stop, error] = std::from_chars(port.data(), end, number); error != std::errc() || stop != end) return 1;
        webview::Options options;
        options.title = "EyeTrackVR: Verify contribution";
        options.url = service_origin(service) + "/challenge?embedded=1";
        options.background = kBackground;
        webview::run(options, [&](webview::Window& window) { collect_token(window, options.url, number, nonce); });
        return 0;
    } catch (const webview::NoEngine&) {
        return kNoEngineExit;
    } catch (const std::exception& error) {
        logger.warning("Verification window failed: {}", typeid(error).name());  // the text may hold page data
        return 1;
    }
}

void collect_token(webview::Window& window, const std::string& expected_url, uint16_t port, const std::string& nonce) {
    const double until = now_s() + kLimitS;
    while (now_s() < until) {
        if (window.wait_closed(kPollS)) return;
        try {
            const std::optional<std::string> url = window.current_url();
            if (!url || *url == "about:blank") continue;
            if (*url != expected_url) break;
            const auto token = window.run_js("document.getElementById('token')?.value || ''");
            if (!token || token->empty() || token->size() > kMaxToken) continue;
            net::TcpSocket connection = net::TcpSocket::connect(net::kLoopback, port, kConnectS);
            connection.send_all(nlohmann::json{{"nonce", nonce}, {"token", *token}}.dump() + "\n");
            break;
        } catch (const std::exception&) {
            // The page is not ready. Never logged, as the text may hold page data
        }
    }
    window.close();
}

}  // namespace etvr::contrib
