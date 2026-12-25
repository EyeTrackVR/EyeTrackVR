#include "camera/camera_enum.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <memory>
#include <system_error>
#include <thread>

#include <opencv2/videoio.hpp>

#include "camera/source_address.hpp"
#include "core/log.hpp"
#include "platform/net.hpp"
#include "platform/process.hpp"

namespace etvr {

std::vector<UvcCamera> windows_uvc_cameras();  // camera_enum_win.cpp

namespace {

const log::Logger logger("camera_enum");

constexpr std::string_view kUvcPrefix = "uvc:";
constexpr std::string_view kIndexPrefix = "index:";
constexpr int kMaxProbeIndex = 10;

std::string index_address(int index) { return fmt::format("{}{}", kIndexPrefix, index); }

bool starts_with(std::string_view text, std::string_view prefix) { return text.substr(0, prefix.size()) == prefix; }

std::string lower(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = source_address::lower(c);
    return out;
}

std::optional<int> parse_int(std::string_view text) {
    int value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    return error == std::errc() && end == text.data() + text.size() ? std::optional(value) : std::nullopt;
}

// Some of a small file of /sys without the space around it. nullopt when there is no such file
std::optional<std::string> read_attribute(const paths::fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return std::nullopt;
    char text[256];
    in.read(text, sizeof text);
    return std::string(source_address::trimmed({text, static_cast<size_t>(in.gcount())}));
}

std::vector<UvcCamera> macos_uvc_cameras() {
    process::RunOptions options;
    options.timeout_s = 8.0;
    options.capture = true;
    try {
        const process::RunResult result = process::run({"system_profiler", "-json", "SPCameraDataType"}, options);
        if (!result.timed_out && result.code == 0) return parse_macos_cameras(result.out);
        if (result.timed_out) logger.debug("macOS camera enumeration failed: timed out");
    } catch (const std::system_error& e) {
        logger.debug("macOS camera enumeration failed: {}", e.what());
    }
    return {};
}

std::vector<int> probe_cv_indices() {
    // DirectShow on Windows, so that OpenCV's obsensor backend never probes every index
    const int backend = os::kIsWindows ? cv::CAP_DSHOW : cv::CAP_ANY;
    std::vector<int> found;
    for (int i = 0; i < kMaxProbeIndex; ++i) {
        cv::VideoCapture capture;
        if (capture.open(i, backend)) found.push_back(i);
    }
    return found;
}

}  // namespace

// ---- Stored USB sources

bool is_uvc_named_source(const CaptureSource& source) {
    const auto* text = std::get_if<std::string>(&source);
    return text && starts_with(*text, kUvcPrefix);
}

std::pair<std::string, std::string> parse_uvc_named_source(std::string_view source) {
    const std::string_view body = source.substr(std::min(kUvcPrefix.size(), source.size()));
    const size_t at = body.rfind('@');
    if (at == std::string_view::npos) return {std::string(body), ""};
    return {std::string(body.substr(0, at)), std::string(body.substr(at + 1))};
}

std::string format_uvc_named_source(std::string_view name, std::string_view address) {
    return fmt::format("{}{}@{}", kUvcPrefix, name, address);
}

std::optional<ResolvedUvc> resolve_uvc_address(const std::vector<UvcCamera>& cameras, std::string_view name, std::string_view address,
                                               const std::set<std::string>& claimed_by_others) {
    if (!address.empty()) {
        if (starts_with(address, kIndexPrefix)) {
            // Good only while a camera has that index
            const auto index = parse_int(address.substr(kIndexPrefix.size()));
            if (index && std::any_of(cameras.begin(), cameras.end(), [&](const UvcCamera& c) { return c.index == *index; }))
                return ResolvedUvc{*index, std::string(address)};
        }
        for (const UvcCamera& camera : cameras)
            if (camera.address == address) return ResolvedUvc{camera.index, camera.address};
    }
    if (!name.empty()) {
        const UvcCamera* match = nullptr;
        int matches = 0, unclaimed = 0;
        for (const UvcCamera& camera : cameras) {
            if (camera.name != name) continue;
            ++matches;
            if (claimed_by_others.count(camera.address)) continue;
            ++unclaimed;
            match = &camera;
        }
        if (unclaimed == 1) {
            if (match->address != address) {
                logger.info("UVC '{}': stored address '{}' not present; auto-routing to unclaimed camera '{}'.", name, address,
                            match->address);
            }
            return ResolvedUvc{match->index, match->address};
        }
        if (unclaimed > 1) {
            logger.debug("UVC name fallback skipped for '{}': {} unclaimed cameras share that name; re-select from the dropdown to "
                         "re-assign by address.",
                         name, unclaimed);
        } else if (matches) {
            logger.debug("UVC name fallback skipped for '{}': the only present match is claimed by another camera; not stealing it.", name);
        }
    }
    std::string listed;
    for (const UvcCamera& camera : cameras) listed += fmt::format("{}('{}', '{}')", listed.empty() ? "" : ", ", camera.name, camera.address);
    logger.debug("UVC resolve failed for '{}'@'{}'; enumerated: [{}]", name, address, listed);
    return std::nullopt;
}

// ---- The list

UvcSystem UvcSystem::real() {
    std::function<std::vector<UvcCamera>()> metadata = macos_uvc_cameras;
    if constexpr (os::kIsWindows) metadata = windows_uvc_cameras;
    if constexpr (os::kIsLinux) metadata = [] { return linux_uvc_cameras(); };
    return {std::move(metadata), probe_cv_indices};
}

UvcCameras::UvcCameras(UvcSystem system, std::function<double()> now) : system_(std::move(system)), now_(std::move(now)) {}

UvcCameras& UvcCameras::shared() {
    static UvcCameras cameras;
    return cameras;
}

std::vector<UvcCamera> UvcCameras::ask_system() const {
    std::vector<UvcCamera> cameras = system_.metadata();
    if (cameras.empty())
        for (const int index : system_.probe_indices()) cameras.push_back({index, "", ""});
    for (UvcCamera& camera : cameras) {
        if (camera.name.empty()) camera.name = fmt::format("Camera {}", camera.index);
        if (camera.address.empty()) camera.address = index_address(camera.index);
    }
    return cameras;
}

std::vector<UvcCamera> UvcCameras::list() {
    const auto cached = [this]() -> std::optional<std::vector<UvcCamera>> {
        std::lock_guard lock(cache_mutex_);
        return cache_ && now_() - cached_at_ < kListTtlS ? cache_ : std::nullopt;
    };
    if (auto cameras = cached()) return std::move(*cameras);
    std::lock_guard asking(ask_mutex_);
    if (auto cameras = cached()) return std::move(*cameras);
    std::vector<UvcCamera> cameras = ask_system();
    std::lock_guard lock(cache_mutex_);
    cache_ = cameras;
    cached_at_ = now_();
    return cameras;
}

void UvcCameras::invalidate(bool force) {
    std::lock_guard lock(cache_mutex_);
    const double now = now_();
    if (!force && now - invalidated_at_ < kListTtlS) return;
    cache_.reset();
    invalidated_at_ = now;
}

bool UvcCameras::present(const UvcDevice& device) {
    if (const auto* path = std::get_if<std::string>(&device)) {
        std::error_code error;
        return paths::fs::exists(paths::from_utf8(*path), error);
    }
    std::lock_guard asking(ask_mutex_);
    const std::vector<UvcCamera> cameras = system_.metadata();
    return std::any_of(cameras.begin(), cameras.end(), [&](const UvcCamera& c) { return c.index == std::get<int>(device); });
}

void UvcCameras::claim(const void* owner, std::string address) {
    std::lock_guard lock(claims_mutex_);
    claims_[owner] = std::move(address);
}

void UvcCameras::release(const void* owner) {
    std::lock_guard lock(claims_mutex_);
    claims_.erase(owner);
}

std::optional<ResolvedUvc> UvcCameras::resolve(std::string_view name, std::string_view address, const void* owner) {
    const std::vector<UvcCamera> cameras = list();
    std::set<std::string> others;
    {
        std::lock_guard lock(claims_mutex_);
        for (const auto& [claimer, claimed] : claims_)
            if (claimer != owner) others.insert(claimed);
    }
    return resolve_uvc_address(cameras, name, address, others);
}

// ---- What the systems say

std::vector<UvcCamera> pair_windows_cameras(const std::vector<std::string>& directshow_names,
                                            const std::vector<std::pair<std::string, std::string>>& pnp) {
    std::map<std::string_view, std::vector<const std::string*>> ids;
    for (const auto& [name, id] : pnp) ids[name].push_back(&id);
    std::map<std::string_view, size_t> used;
    std::vector<UvcCamera> cameras;
    for (const std::string& name : directshow_names) {
        const int index = static_cast<int>(cameras.size());
        const auto found = ids.find(name);
        size_t& next = used[name];
        const bool has_id = found != ids.end() && next < found->second.size();
        cameras.push_back({index, name, has_id ? *found->second[next++] : index_address(index)});
    }
    return cameras;
}

std::vector<UvcCamera> linux_uvc_cameras(const paths::fs::path& dev_dir, const paths::fs::path& sysfs_dir, const paths::fs::path& by_id_dir) {
    namespace fs = paths::fs;
    std::vector<UvcCamera> cameras;
    std::error_code error;
    for (fs::directory_iterator it(dev_dir, error), end; !error && it != end; it.increment(error)) {
        const std::string node = paths::to_utf8(it->path().filename());
        if (!starts_with(node, "video") || node.size() == 5 || node[5] < '0' || node[5] > '9') continue;
        const auto number = parse_int(std::string_view(node).substr(5));
        if (!number) continue;
        const auto position = read_attribute(sysfs_dir / node / "index");
        if (position && !position->empty() && parse_int(*position).value_or(0) != 0) continue;  // a UVC camera's metadata node
        std::string name = read_attribute(sysfs_dir / node / "name").value_or("");
        cameras.push_back({*number, name.empty() ? "Camera" : std::move(name), paths::to_utf8(it->path())});
    }
    std::sort(cameras.begin(), cameras.end(), [](const UvcCamera& a, const UvcCamera& b) { return a.index < b.index; });

    std::vector<fs::path> links;
    std::error_code links_error;
    for (fs::directory_iterator it(by_id_dir, links_error), end; !links_error && it != end; it.increment(links_error))
        links.push_back(it->path());
    std::sort(links.begin(), links.end());
    std::map<fs::path, std::string> by_target;
    for (const fs::path& link : links) {
        std::error_code broken;
        const fs::path target = fs::canonical(link, broken);
        if (!broken) by_target[target] = paths::to_utf8(link);
    }
    for (UvcCamera& camera : cameras) {
        std::error_code broken;
        const auto link = by_target.find(fs::canonical(paths::from_utf8(camera.address), broken));
        if (!broken && link != by_target.end()) camera.address = link->second;
    }
    return cameras;
}

std::vector<UvcCamera> parse_macos_cameras(std::string_view json) {
    const Json data = Json::parse(json, nullptr, false);
    if (!data.is_object()) return {};
    const auto list = data.find("SPCameraDataType");
    if (list == data.end() || !list->is_array()) return {};
    std::vector<UvcCamera> cameras;
    for (const Json& entry : *list) {
        const auto text = [&](const char* key) {
            const auto value = entry.find(key);
            return value != entry.end() && value->is_string() ? value->get<std::string>() : std::string();
        };
        if (!entry.is_object()) continue;
        std::string name = text("_name");
        if (name.empty()) name = "Camera";
        std::string address = text("spcamera_unique-id");  // AVFoundation's
        if (address.empty()) address = text("spcamera_model-id");
        if (address.empty()) address = name;
        cameras.push_back({static_cast<int>(cameras.size()), std::move(name), std::move(address)});
    }
    return cameras;
}

// ---- Trackers on the LAN

std::vector<std::string> discover_etvr_mdns_sources(std::vector<std::string> hosts, double timeout_s,
                                                    std::function<bool(const std::string& host)> resolves) {
    if (!resolves) resolves = [](const std::string& host) { return !net::resolve(host).empty(); };
    // Owned by the lookups too: one that hangs outlives this call
    struct Search {
        std::vector<std::string> hosts;
        std::function<bool(const std::string&)> resolves;
        std::mutex mutex;
        std::condition_variable changed;
        std::vector<char> found;
        size_t running = 0;
    };
    const auto search = std::make_shared<Search>();
    search->hosts = std::move(hosts);
    search->resolves = std::move(resolves);
    search->found.resize(search->hosts.size());
    search->running = search->hosts.size();
    for (size_t i = 0; i < search->hosts.size(); ++i) {
        const auto look_up = [search, i] {
            bool found = false;
            try {
                found = search->resolves(search->hosts[i]);
            } catch (const std::exception& e) {
                logger.debug("Looking up {} failed: {}", search->hosts[i], e.what());
            }
            std::lock_guard lock(search->mutex);
            search->found[i] = found;
            --search->running;
            search->changed.notify_all();
        };
        std::thread(look_up).detach();
    }
    std::unique_lock lock(search->mutex);
    search->changed.wait_for(lock, std::chrono::duration<double>(std::max(0.0, timeout_s)), [&] { return search->running == 0; });
    std::vector<std::string> sources;
    for (size_t i = 0; i < search->hosts.size(); ++i)
        if (search->found[i]) sources.push_back("http://" + search->hosts[i] + "/");
    return sources;
}

// ---- Trackers on serial ports

std::string serial_port_key(std::string_view device) {
    std::string key(source_address::trimmed(device));
    if (key.empty()) return key;
    if constexpr (os::kIsWindows) {
        for (char& c : key)
            if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        return key;
    }
    while (key.size() > 1 && key.back() == '/') key.pop_back();
    std::error_code error;
    const paths::fs::path full = paths::fs::absolute(paths::from_utf8(key), error);
    if (error) return key;
    const paths::fs::path target = paths::fs::weakly_canonical(full, error);
    return error ? key : paths::to_utf8(target);
}

bool probe_serial_for_jpeg(const std::string& device, double timeout_s, const serial::PortOpener& open_port) {
    constexpr std::string_view kSoi = "\xff\xd8\xff";
    serial::PortOptions options;
    options.baud = kSerialBaud;
    options.read_timeout_s = 0.15;
    options.exclusive = true;
    try {
        const auto port = open_port(device, options);
        port->discard_input();
        std::string buffer;
        const double deadline = now_s() + timeout_s;
        while (now_s() < deadline) {
            char chunk[1024];
            buffer.append(chunk, port->read(chunk, sizeof chunk));
            if (buffer.find(kSoi) != std::string::npos) return true;
            if (buffer.size() > 8192) buffer.erase(0, buffer.size() - 2048);
        }
    } catch (const std::system_error&) {  // in use, not allowed or gone
    }
    return false;
}

std::vector<std::pair<std::string, std::string>> discover_etvr_serial_cameras(const std::vector<CaptureSource>& skip, double timeout_s,
                                                                              const serial::PortLister& list_ports,
                                                                              const serial::PortOpener& open_port) {
    constexpr size_t kWorkers = 4;
    std::set<std::string> skipped;
    for (const CaptureSource& source : skip) {
        const auto* text = std::get_if<std::string>(&source);
        if (text && !source_address::trimmed(*text).empty()) skipped.insert(serial_port_key(*text));
    }
    std::vector<serial::PortInfo> ports;
    for (serial::PortInfo& port : list_ports()) {
        const std::string name = lower(port.device);
        if (name.find("bluetooth") != std::string::npos || name.find("debug-console") != std::string::npos) continue;
        if (!skipped.count(serial_port_key(port.device))) ports.push_back(std::move(port));
    }

    std::vector<char> streaming(ports.size());
    std::atomic<size_t> next{0};
    std::vector<std::thread> workers;
    for (size_t w = 0; w < std::min(kWorkers, ports.size()); ++w) {
        workers.emplace_back([&] {
            for (size_t i; (i = next++) < ports.size();) {
                try {
                    streaming[i] = probe_serial_for_jpeg(ports[i].device, timeout_s, open_port);
                } catch (const std::exception& e) {
                    logger.debug("Serial probe {} raised: {}", ports[i].device, e.what());
                }
            }
        });
    }
    for (std::thread& worker : workers) worker.join();

    std::vector<std::pair<std::string, std::string>> found;
    for (size_t i = 0; i < ports.size(); ++i) {
        if (!streaming[i]) continue;
        const std::string& device = ports[i].device;
        const std::string_view description = source_address::trimmed(ports[i].description);
        const bool says_more = !description.empty() && description != "n/a" && lower(description) != lower(device);
        found.emplace_back(says_more ? fmt::format("{} ({})", description, device) : device, device);
    }
    std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.second < b.second; });
    return found;
}

}  // namespace etvr
