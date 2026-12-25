#include "contrib/log_tail.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <deque>
#include <system_error>
#include <utility>

#include "contrib/unicode_text.hpp"

namespace etvr::contrib {
namespace {

namespace fs = paths::fs;

using Entries = std::vector<std::string_view>;

constexpr size_t kStamp = 24;  // "2026-12-01 10:00:00,000 "

// Whether a line starts an entry of the app's log. One that doesn't goes on with the entry above it
bool has_stamp(std::string_view line) {
    constexpr std::string_view kShape = "0000-00-00 00:00:00,000 ";
    static_assert(kShape.size() == kStamp);
    if (line.size() < kStamp) return false;
    for (size_t i = 0; i < kStamp; ++i)
        if (kShape[i] == '0' ? line[i] < '0' || line[i] > '9' : line[i] != kShape[i]) return false;
    return true;
}

bool is_problem(std::string_view entry) {
    if (!has_stamp(entry)) return false;
    const std::string_view rest = entry.substr(kStamp);
    for (const std::string_view level : {"WARNING", "ERROR", "CRITICAL"}) {
        if (rest.substr(0, level.size()) != level) continue;
        const std::u32string next = unicode::decode(rest.substr(level.size(), 4));
        return next.empty() || !unicode::is_word(next[0]);
    }
    return false;
}

// The lines grouped into entries: a line with a time and those that go on with it, such as a traceback
Entries log_entries(std::string_view text) {
    Entries entries;
    bool stamped = false;
    while (true) {
        const size_t end = text.find('\n');
        const std::string_view line = text.substr(0, end);
        const bool starts = has_stamp(line);
        if (stamped && !starts) {
            entries.back() = {entries.back().data(), static_cast<size_t>(line.data() + line.size() - entries.back().data())};
        } else {
            entries.push_back(line);
            stamped = starts;
        }
        if (end == std::string_view::npos) return entries;
        text.remove_prefix(end + 1);
    }
}

// Entries in a row that differ only in their time become the first of them and a count, whose text goes to added
Entries fold_repeats(const Entries& entries, std::deque<std::string>& added) {
    Entries folded;
    std::string_view previous, last;
    size_t repeats = 0;
    bool any = false;
    const auto close_run = [&] {
        if (repeats == 0) return;
        const std::string until = last.empty() ? "" : fmt::format(", last at {}", last);
        added.push_back(fmt::format("    [the entry above repeated {} more time{}{}]", repeats, repeats > 1 ? "s" : "", until));
        folded.push_back(added.back());
    };
    for (const std::string_view entry : entries) {
        const bool stamped = has_stamp(entry);
        const std::string_view key = stamped ? entry.substr(kStamp) : entry;
        if (any && key == previous && !unicode::strip(key).empty()) {
            ++repeats;
            last = stamped ? entry.substr(0, kStamp - 1) : std::string_view();
            continue;
        }
        close_run();
        folded.push_back(entry);
        previous = key;
        repeats = 0;
        any = true;
    }
    close_run();
    return folded;
}

std::string join(const Entries& entries, std::string_view end) {
    size_t size = end.size();
    for (const std::string_view entry : entries) size += entry.size() + 1;
    std::string out;
    out.reserve(size);
    for (size_t i = 0; i < entries.size(); ++i) {
        if (i > 0) out += '\n';
        out += entries[i];
    }
    return out.append(end);
}

// The last limit bytes, from the first whole line in them
std::string newest_bytes(const std::string& text, size_t limit) {
    if (text.size() <= limit) return text;
    const std::string tail = unicode::to_valid(std::string_view(text).substr(text.size() - limit));
    const size_t line = tail.find('\n');
    return line == std::string::npos ? tail : tail.substr(line + 1);
}

void replace_all(std::string& text, std::string_view from, std::string_view to) {
    std::string out;
    out.reserve(text.size() + text.size() / 32);
    size_t start = 0;
    for (size_t found; (found = text.find(from, start)) != std::string::npos; start = found + from.size())
        out.append(text, start, found - start).append(to);
    text = std::move(out.append(text, start, std::string::npos));
}

}  // namespace

std::optional<fs::path> previous_log(const fs::path& current, const fs::path& directory) {
    std::vector<std::pair<fs::file_time_type, fs::path>> logs;
    std::error_code ec;
    for (fs::directory_iterator entry(directory, ec), end; !ec && entry != end; entry.increment(ec)) {
        const std::string name = paths::to_utf8(entry->path().filename());
        if (name.rfind("eyetrackapp-", 0) != 0 || entry->path().extension() != ".log") continue;
        std::error_code same_ec;
        if (!current.empty() && fs::equivalent(entry->path(), current, same_ec)) continue;
        logs.emplace_back(entry->last_write_time(same_ec), entry->path());
    }
    if (logs.empty()) return std::nullopt;
    return std::max_element(logs.begin(), logs.end())->second;
}

std::vector<fs::path> session_log_files(const fs::path& source) {
    const std::string prefix = paths::to_utf8(source.filename()) + ".";
    std::vector<std::pair<int, fs::path>> rotated;
    std::error_code ec;
    const fs::path folder = source.has_parent_path() ? source.parent_path() : fs::path(".");
    for (fs::directory_iterator entry(folder, ec), end; !ec && entry != end; entry.increment(ec)) {
        const std::string name = paths::to_utf8(entry->path().filename());
        if (name.rfind(prefix, 0) != 0) continue;
        const std::string number = name.substr(prefix.size());
        if (number.empty() || number.size() > 6 || number.find_first_not_of("0123456789") != std::string::npos) continue;
        rotated.emplace_back(std::stoi(number), entry->path());
    }
    std::sort(rotated.rbegin(), rotated.rend());
    std::vector<fs::path> files;
    for (auto& [number, path] : rotated) files.push_back(std::move(path));
    files.push_back(source);
    return files;
}

CondensedLog condense_log(std::string_view text, size_t limit, size_t newline_bytes) {
    const std::string_view end = !text.empty() && text.back() == '\n' ? "\n" : "";
    text.remove_suffix(end.size());
    CondensedLog out;
    std::deque<std::string> added;
    Entries entries;
    {
        const Entries grouped = log_entries(text);
        entries = fold_repeats(grouped, added);
        out.folded = entries.size() != grouped.size();
    }
    std::vector<size_t> costs;
    costs.reserve(entries.size());
    size_t total = 0;
    for (const std::string_view entry : entries) {
        const auto newlines = static_cast<size_t>(std::count(entry.begin(), entry.end(), '\n'));
        costs.push_back(entry.size() + newlines * (newline_bytes - 1) + newline_bytes);
        total += costs.back();
    }
    if (total <= limit) {
        out.text = join(entries, end);
        return out;
    }
    out.shortened = true;

    size_t head_end = 0, used_head = 0;
    while (head_end < entries.size() && used_head + costs[head_end] <= limit / 8) used_head += costs[head_end++];
    size_t tail_start = entries.size(), used_tail = 0;
    while (tail_start > head_end && used_tail + costs[tail_start - 1] <= limit - used_head - limit / 4) used_tail += costs[--tail_start];
    if (tail_start == entries.size()) {
        // The newest entry alone is over the limit: nothing to choose between
        out.text = newest_bytes(join(entries, end), limit / newline_bytes);
        return out;
    }
    std::deque<size_t> problems;  // newest first
    size_t used_problems = 0;
    for (size_t i = tail_start; i-- > head_end;) {
        if (used_problems + costs[i] > limit / 4 || !is_problem(entries[i])) continue;
        problems.push_back(i);
        used_problems += costs[i];
    }
    // Room the warnings did not need goes to more of the newest entries
    size_t spare = limit - used_head - used_tail - used_problems;
    while (tail_start > head_end) {
        if (!problems.empty() && problems.front() == tail_start - 1) problems.pop_front();  // already counted
        else if (costs[tail_start - 1] <= spare) spare -= costs[tail_start - 1];
        else break;
        --tail_start;
    }

    Entries kept(entries.begin(), entries.begin() + static_cast<std::ptrdiff_t>(head_end));
    if (tail_start > head_end) {
        added.push_back(fmt::format("[... {} entries left out here; the warnings and errors among them are kept:]",
                                    tail_start - head_end - problems.size()));
        kept.push_back(added.back());
        for (auto problem = problems.rbegin(); problem != problems.rend(); ++problem) kept.push_back(entries[*problem]);
        kept.push_back("[... the newest entries follow]");
    }
    kept.insert(kept.end(), entries.begin() + static_cast<std::ptrdiff_t>(tail_start), entries.end());
    out.text = join(kept, end);
    return out;
}

void write_tail(const fs::path& source, const fs::path& destination, size_t limit) {
    std::string data;
    for (const fs::path& path : session_log_files(source)) {
        try {
            data += paths::read_file(path);
        } catch (const fs::filesystem_error&) {
            if (path == source) throw;  // an older file can be rolled away while it is read
        }
    }
    std::string text = unicode::to_valid(data);
    text.erase(std::remove(text.begin(), text.end(), '\0'), text.end());
    const bool crlf = text.find("\r\n") != std::string::npos;
    if (crlf) replace_all(text, "\r\n", "\n");
    CondensedLog log = condense_log(text, limit, crlf ? 2 : 1);
    if (log.folded || log.shortened) {
        std::string changes = log.folded ? "repeated entries folded" : "";
        if (log.shortened) {
            if (log.folded) changes += "; ";
            changes += "shortened to the start, the warnings and errors, and the newest entries";
        }
        log.text = fmt::format("[this session's log is {:.1f} MiB: {}]\n", static_cast<double>(data.size()) / (1024.0 * 1024.0), changes) + log.text;
    }
    if (crlf) replace_all(log.text, "\n", "\r\n");
    paths::atomic_write(destination, log.text);
}

}  // namespace etvr::contrib
