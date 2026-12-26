// Where recordings are kept, and what is written there (the file half of data_collection.py). Any thread; all of it blocks
#pragma once
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json_fwd.hpp>

#include "core/paths.hpp"

namespace etvr::contrib {

inline constexpr const char* kDataCollectionVersion = "v6";  // starts every file name
inline constexpr const char* kCaptureZipSuffix = "_ETVR_User_Data_Output.zip";
inline constexpr const char* kCaptureFolderSuffix = "_ETVR_Output";

// The absolute, owner-only "captures" folder in the user data folder, created when missing.
// Throws std::filesystem::filesystem_error when it can't be created
paths::fs::path capture_dir();
// Deletes a recording once it is sealed, replaced or abandoned. Only ZIPs this app wrote into capture_dir(): any other path
// is left alone. Never throws
void discard_capture(const paths::fs::path& zip);
// Removes the ZIPs and working folders an earlier run left in capture_dir(). Never throws. Not while recording
void sweep_captures();
// output_dir as <version>_<seed><kCaptureZipSuffix> beside it, member names starting with the folder's own name.
// Throws zip::Error or filesystem_error
paths::fs::path zip_output(std::string_view seed, const paths::fs::path& output_dir);
// capture_manifest.json, replacing an earlier one. Throws filesystem_error
void write_manifest(const paths::fs::path& output_dir, const nlohmann::json& manifest);
// gaze_range_degrees of the manifest from the overlay's log, rounded to 3 decimals. None when the log lacks it
std::optional<nlohmann::json> overlay_gaze_range(std::string_view overlay_log);

struct VideoCodec {
    std::string fourcc;     // four characters
    std::string container;  // file extension
    bool operator==(const VideoCodec& other) const { return fourcc == other.fourcc && container == other.container; }
};
// In the order to try. ARM64 outside Windows never tries H.264: OpenCV maps it to a hardware encoder there
std::vector<VideoCodec> video_codecs(bool windows, bool arm64);
// The first codec OpenCV opens a 240x240 writer for in capture_dir(), MJPG in AVI when none does
VideoCodec find_video_codec();

}  // namespace etvr::contrib
