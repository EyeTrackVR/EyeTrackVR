// The session logs a bug report attaches, folded and shortened (contributions/report_window.py). Any thread
#pragma once
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/log.hpp"
#include "core/paths.hpp"

namespace etvr::contrib {

// At most this much of each session's log is attached; issue_bundle() caps the report at 8 MiB
inline constexpr size_t kLogTailBytes = 3 * 1024 * 1024;

// The most recently written eyetrackapp-*.log in directory that is not current: the session that crashed, if any
std::optional<paths::fs::path> previous_log(const paths::fs::path& current, const paths::fs::path& directory = log::directory());

// One session's files, oldest first: the rotated <name>.N, then source, which the app may still be writing
std::vector<paths::fs::path> session_log_files(const paths::fs::path& source);

struct CondensedLog {
    std::string text;
    bool folded = false;     // repeats became one entry and a count
    bool shortened = false;  // cut to the start, the warnings and errors, and the newest entries
};
// text (UTF-8, "\n" lines) in about limit bytes, each newline counted as newline_bytes. The lines saying what was left out
// come on top of the limit
CondensedLog condense_log(std::string_view text, size_t limit, size_t newline_bytes = 1);

// Copies the whole session behind source into destination as valid UTF-8 of about limit bytes, keeping the log's own line
// ends. Throws std::filesystem::filesystem_error when source can't be read or destination can't be written
void write_tail(const paths::fs::path& source, const paths::fs::path& destination, size_t limit = kLogTailBytes);

}  // namespace etvr::contrib
