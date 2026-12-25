// Finds cameras: USB (UVC) cameras with addresses that survive a replug, ETVR trackers on serial ports and on the LAN
// (camera_enum.py)
#pragma once
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "core/clock.hpp"
#include "core/config.hpp"
#include "core/paths.hpp"
#include "platform/os.hpp"
#include "platform/serial_port.hpp"

namespace etvr {

// ---- Stored USB sources: "uvc:<name>@<address>" ----

bool is_uvc_named_source(const CaptureSource& source);
// (name, address), split at the last "@". Without one the address is ""
std::pair<std::string, std::string> parse_uvc_named_source(std::string_view source);
std::string format_uvc_named_source(std::string_view name, std::string_view address);

struct UvcCamera {
    int index = 0;        // for cv::VideoCapture. On Linux the N of /dev/videoN
    std::string name;     // as the system calls it. Not unique
    std::string address;  // stable per device: PnP DeviceID (Windows), /dev/v4l/by-id link or /dev path (Linux),
                          // AVFoundation id (macOS), or "index:N" when there is nothing better
    bool operator==(const UvcCamera&) const = default;
};

struct ResolvedUvc {
    int index = 0;
    std::string address;  // where the camera is now: not always the stored address
    bool operator==(const ResolvedUvc&) const = default;
};
// Finds a stored (name, address) in the list: by address, else by name when just one camera of that name is not in
// claimed_by_others. nullopt when it isn't there or can't be told apart
std::optional<ResolvedUvc> resolve_uvc_address(const std::vector<UvcCamera>& cameras, std::string_view name, std::string_view address,
                                               const std::set<std::string>& claimed_by_others = {});

// What an open USB camera was opened as: a cv index, or a /dev path (Linux)
using UvcDevice = std::variant<int, std::string>;

// How the system is asked. Both functions block
struct UvcSystem {
    // What the system says about its cameras, in cv index order. Empty when it says nothing. Up to 8 s on Windows and macOS
    std::function<std::vector<UvcCamera>()> metadata;
    // Fallback: opens cv indices 0 to 9 and returns the working ones
    std::function<std::vector<int>()> probe_indices;

    static UvcSystem real();
};

// The list of USB cameras, cached for kListTtlS, and which capture thread uses which. Any thread
class UvcCameras {
public:
    static constexpr double kListTtlS = 10.0;

    explicit UvcCameras(UvcSystem system = UvcSystem::real(), std::function<double()> now = now_s);
    UvcCameras(const UvcCameras&) = delete;
    static UvcCameras& shared();  // the app's one

    // Blocks while it asks the system; one thread asks, others wait for its answer
    std::vector<UvcCamera> list();
    // The next list() asks again. Without force at most once per kListTtlS
    void invalidate(bool force = false);
    // True when the device is connected now. Asks the system each time for an index (blocks); looks for the file of a path
    bool present(const UvcDevice& device);

    // owner: any address unique to the camera object. It can hold one claim
    void claim(const void* owner, std::string address);
    void release(const void* owner);
    // resolve_uvc_address in list(), leaving out what other owners claimed
    std::optional<ResolvedUvc> resolve(std::string_view name, std::string_view address, const void* owner);

private:
    std::vector<UvcCamera> ask_system() const;

    const UvcSystem system_;
    const std::function<double()> now_;
    std::mutex ask_mutex_;    // held while the system is asked; taken before cache_mutex_
    std::mutex cache_mutex_;  // the three below
    std::optional<std::vector<UvcCamera>> cache_;
    double cached_at_ = 0.0;
    double invalidated_at_ = -999.0;
    std::mutex claims_mutex_;
    std::map<const void*, std::string> claims_;
};

// ---- The parts of UvcSystem::real() that need no camera ----

// Cameras by DirectShow order. pnp: (friendly name, DeviceID) in PnP order. Same-named cameras take their ids in that order;
// one without an id gets "index:N"
std::vector<UvcCamera> pair_windows_cameras(const std::vector<std::string>& directshow_names,
                                            const std::vector<std::pair<std::string, std::string>>& pnp);
// Capture nodes only: the metadata node a UVC camera also registers is left out
std::vector<UvcCamera> linux_uvc_cameras(const paths::fs::path& dev_dir = "/dev",
                                         const paths::fs::path& sysfs_dir = "/sys/class/video4linux",
                                         const paths::fs::path& by_id_dir = "/dev/v4l/by-id");
// From `system_profiler -json SPCameraDataType`. Empty for anything else
std::vector<UvcCamera> parse_macos_cameras(std::string_view json);

// ---- ETVR trackers on the LAN ----

// "http://ETVR-Left.local/" and "http://ETVR-Right.local/", those whose name resolves within timeout_s, in the order of hosts.
// Blocks up to timeout_s. resolves runs on threads of its own that may go on after the return: it must own what it uses.
// nullptr: a real lookup
std::vector<std::string> discover_etvr_mdns_sources(std::vector<std::string> hosts = {"ETVR-Left.local", "ETVR-Right.local"},
                                                    double timeout_s = 5.0,
                                                    std::function<bool(const std::string& host)> resolves = nullptr);

// ---- ETVR trackers on serial ports ----

// The firmware's speed. Higher rates don't work on macOS
inline constexpr int kSerialBaud = os::kIsMac ? 115'200 : 3'000'000;
inline constexpr double kSerialProbeTimeoutS = 4.0;

// Comparable identity of a port: upper case on Windows, else the path with links followed. "" for a blank one
std::string serial_port_key(std::string_view device);
// Opens the port for itself alone and waits for the start of a JPEG. False also when it can't be opened. Blocks up to timeout_s
bool probe_serial_for_jpeg(const std::string& device, double timeout_s, const serial::PortOpener& open_port = serial::open_port);
// (label, device) of the ports that send JPEGs, sorted by device. Probes up to 4 at a time and blocks until all are done.
// skip: the configured sources; probing a port in use would disturb it. Only texts in it count
std::vector<std::pair<std::string, std::string>> discover_etvr_serial_cameras(
    const std::vector<CaptureSource>& skip = {}, double timeout_s = kSerialProbeTimeoutS,
    const serial::PortLister& list_ports = serial::list_ports, const serial::PortOpener& open_port = serial::open_port);

}  // namespace etvr
