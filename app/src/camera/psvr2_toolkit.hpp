// The PSVR2's eye cameras through the PSVR2 Toolkit: psvr2:// (psvr2_toolkit.py)
// The PSVR2 Toolkit (https://github.com/BnuuySolutions/PSVR2Toolkit, MIT) is a SteamVR driver add-on for Windows
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <opencv2/core.hpp>

#include "core/config.hpp"
#include "core/sync.hpp"
#include "platform/os.hpp"
#include "platform/shared_memory.hpp"

namespace etvr {

bool is_psvr2_source(const CaptureSource& source);

// Why there is no picture. The UI has a text for each
enum class Psvr2Problem {
    None,
    NotSupported,  // not Windows
    NoToolkit,
    NotRunning,  // SteamVR or the headset is off
    Blocked,
    NoPictures,
    Incompatible,
};

struct Psvr2Picture {
    cv::Mat gray;  // CV_8UC1, 400x200: both eyes, the left one on the left. The caller's own
    double capture_ts = 0.0;  // now_s()
};

namespace psvr2 {

inline constexpr const char* kSource = "psvr2://";
inline constexpr const char* kLabel = "PSVR2 (PSVR2 Toolkit)";  // in the camera lists: product names, not translated

inline constexpr bool supported() { return os::kIsWindows; }

// ---- Filling the source in for PSVR2 mode. is_supported: supported(), or a test's choice ----

// The setup wizard's PSVR2 choice: Bigscreen mode with the PSVR model
bool is_psvr2_mode(const Settings& settings);
// No source, or a default address of EyeTrackVR's own Wi-Fi trackers: nobody chose it for a PSVR2
bool replaceable(const CaptureSource& source);
// (label, source) for the camera lists: one entry or none
std::vector<std::pair<std::string, std::string>> dropdown_sources(bool is_supported = supported());
// The labels the Tracking page offers: only in PSVR2 mode
std::vector<std::string> dropdown_labels(const Settings& settings, bool is_supported = supported());
bool wants_autofill(const Config& config, bool is_supported = supported());
// At startup: points a saved PSVR2 setup with no usable source at the Toolkit, and saves. True when it did, also when saving
// failed (logged)
bool fix_saved_source(ConfigStore& store, bool is_supported = supported());

// ---- The Toolkit's shared memory. Numbers are little-endian ----

inline constexpr const char* kShareName = "CUSTOM_SHARE_VRT2_WIN";
inline constexpr size_t kGazeCounter = 0x148;   // u32 offset: goes up with each gaze reading
inline constexpr size_t kImageCounter = 0x150;  // u32 offset: pictures written so far. Picture n (from 1) is in slot (n - 1) % kSlots
inline constexpr size_t kImages = 0x154;        // offset of slot 0
inline constexpr size_t kSlots = 8;
inline constexpr size_t kSlotBytes = 0x200100;
inline constexpr size_t kImagesEnd = kImages + kSlots * kSlotBytes;
inline constexpr int kWidth = 400, kHeight = 200;
inline constexpr size_t kHeaderBytes = 0x100;  // the pixels follow
inline constexpr size_t kPictureBytes = kHeaderBytes + kWidth * kHeight;
inline constexpr uint16_t kEyePictureType = 6;

// The start of a slot, unpacked
struct Header {
    char magic[2] = {};  // "VI"
    uint16_t version = 0;
    uint32_t total_size = 0;
    uint32_t headset_time_us = 0;
    uint32_t unknown = 0;
    uint16_t type = 0;  // kEyePictureType
};
inline constexpr size_t kPackedHeaderBytes = 18;  // as stored: no padding
Header parse_header(std::string_view raw);         // of kPackedHeaderBytes or more
std::string header_problem(const Header& header);  // "" when it is an eye picture
// Whether picture number `count` was whole when read, by the picture counter after the read: the driver writes picture n + 8
// over n and counts it afterwards
bool picture_intact(uint32_t count, uint32_t count_after);

// The Toolkit's driver has left its note in the user's temp folder. temp_folders: %TMP% and %TEMP%; is_folder only gets local paths
bool toolkit_installed(const std::vector<std::string>& temp_folders, const std::function<bool(const std::string&)>& is_folder);
bool toolkit_installed();

}  // namespace psvr2

struct Psvr2ReaderDeps {
    // As SharedMemory::open. The default takes any size: the reader checks it
    std::function<std::unique_ptr<SharedMemory>(std::error_code& error)> open_memory = [](std::error_code& error) {
        return SharedMemory::open(psvr2::kShareName, 0, error);
    };
    std::function<bool()> installed = [] { return psvr2::toolkit_installed(); };
    bool is_supported = psvr2::supported();
    double retry_s = 1.0;
    double quiet_s = 3.0;  // no new picture for this long: let go of the memory and start over
};

// The newest eye picture, for one capture thread: every member belongs to that thread
class Psvr2Reader {
public:
    explicit Psvr2Reader(Psvr2ReaderDeps deps = {});
    ~Psvr2Reader();  // lets go of the memory
    Psvr2Reader(const Psvr2Reader&) = delete;

    // A picture not returned before. Blocks up to timeout_s, or until cancelled; then nullopt. Opens the memory, and opens it
    // again after a failure
    std::optional<Psvr2Picture> read(double timeout_s, const Event& cancelled);
    // Why there are no pictures. None while they arrive and before the first verdict
    Psvr2Problem problem() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace etvr
