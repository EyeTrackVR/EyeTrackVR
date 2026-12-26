// What reports and submissions keep of the user's text, against the Python release (golden/contrib_core.py)
#include <algorithm>

#include <fmt/format.h>

#include "contrib/bundles.hpp"
#include "contrib/log_tail.hpp"
#include "contrib/notice.hpp"
#include "contrib/python_json.hpp"
#include "core/clock.hpp"
#include "core/i18n.hpp"
#include "doctest.h"
#include "platform/private_files.hpp"
#include "support.hpp"

using namespace etvr;
using namespace etvr::contrib;
namespace fs = etvr::paths::fs;

namespace {

const Json& golden() {
    static const Json data = golden_json("contrib/text.json");
    return data;
}

std::string log_line(int second, const char* level, const std::string& message) {
    return fmt::format("2026-12-01 10:{:02d}:{:02d},{:03d} {:<8} [MainThread] osc.osc: {}", second / 60, second % 60, second % 1000, level, message);
}

std::vector<std::string> lines_of(const std::string& text) {
    std::vector<std::string> lines;
    for (size_t start = 0; start < text.size();) {
        const size_t end = std::min(text.find('\n', start), text.size());
        lines.push_back(text.substr(start, end - start));
        start = end + 1;
    }
    return lines;
}

std::string read_tail(const fs::path& source, size_t limit = kLogTailBytes) {
    const fs::path out = source.parent_path() / "tail.txt";
    write_tail(source, out, limit);
    return paths::read_file(out);
}

}  // namespace

TEST_CASE("redaction replaces exactly what the Python release replaces") {
    for (const Json& entry : golden()["redact"]) {
        const auto text = entry[0].get<std::string>();
        INFO(text);
        CHECK(redact(text) == entry[1].get<std::string>());
    }
}

TEST_CASE("redaction replaces private details and keeps times and ratios") {
    const char* kept[] = {"2026-11-24 15:56:01,123 INFO started", "at 15:56:01.500 the camera", "aspect 4:3:2", "frame 10:20:30:40",
                          "version 1.2.3"};
    for (const char* text : kept) CHECK(redact(text) == text);
    const std::pair<const char*, const char*> replaced[] = {
        {"peer 2001:0db8:85a3:0000:0000:8a2e:0370:7334 up", "peer <IP> up"},
        {"peer fe80::1%eth0 up", "peer <IP> up"},
        {"peer ::ffff:192.168.1.5 up", "peer <IP> up"},
        {"2001:db8::1:timeout", "<IP>:timeout"},
        {"camera at 192.168.1.20:80", "camera at <IP>:80"},
        {"C:\\Users\\John Smith\\AppData\\Local", "<HOME>\\AppData\\Local"},
        {"/home/alice and then text", "<HOME> and then text"},
        {"Authorization: Bearer abc.def.ghi", "Authorization=<REDACTED> <REDACTED>"},
        {"sent Bearer abc.def.ghi to the service", "sent Bearer <REDACTED> to the service"},
        {"password=hunter2 user=x", "password=<REDACTED> user=x"},
        {"mail someone@example.com now", "mail <EMAIL> now"},
        {"key AKIAABCDEFGHIJKLMNOP used", "key <AWS_ACCESS_KEY> used"},
    };
    for (const auto& [text, expected] : replaced) CHECK(redact(text) == expected);
}

TEST_CASE("redaction takes linear time on text made to slow it down") {
    constexpr size_t kSize = 2'000'000;
    for (const std::string& piece : {"a", "a.", "@", "a@", ":", "1:", "C:\\Users\\ ", "token ", "/", "1.", "a@b."}) {
        std::string text;
        while (text.size() < kSize) text += piece;
        INFO(piece);
        const double start = now_s();
        redact(text);
        CHECK(now_s() - start < 5);
    }
}

TEST_CASE("the headset text is cleaned as the Python release cleans it") {
    for (const Json& entry : golden()["hmd"]) {
        const auto text = entry[0].get<std::string>();
        INFO(entry[0].dump());
        if (entry[1].is_null()) CHECK_THROWS_AS(clean_hmd(text), Error);
        else CHECK(clean_hmd(text) == entry[1].get<std::string>());
    }
}

TEST_CASE("logs are folded and shortened as in the Python release") {
    for (const Json& entry : golden()["logs"]) {
        const CondensedLog log = condense_log(entry[0].get<std::string>(), entry[1].get<size_t>(), entry[2].get<size_t>());
        CHECK(log.text == entry[3].get<std::string>());
        CHECK(log.folded == entry[4].get<bool>());
        CHECK(log.shortened == entry[5].get<bool>());
    }
}

TEST_CASE("a short log is attached as it is, a damaged one as valid text") {
    const private_files::TempDir folder("etvr-log-");
    const fs::path source = folder.path() / "eyetrackapp-1.log";
    const std::string text = "2026-12-01 10:00:00,000 INFO     [MainThread] app: one\r\n\r\nplain line\r\n";
    paths::atomic_write(source, text);
    CHECK(read_tail(source) == text);

    std::string old_lines;
    for (int i = 0; i < 100; ++i) old_lines += "old line\n";
    paths::atomic_write(source, old_lines + "neue Zeile ü\n" + std::string("\xff\x00"
                                                                          "end\n",
                                                                          6));
    const std::string tail = read_tail(source, 64);
    CHECK(tail.starts_with("[this session's log is 0.0 MiB: "));
    CHECK(tail.find("neue Zeile ü\n\xEF\xBF\xBD"
                    "end\n") != std::string::npos);
}

TEST_CASE("repeated entries fold, so the rest of a long log fits") {
    const private_files::TempDir folder("etvr-log-");
    const fs::path source = folder.path() / "eyetrackapp-1.log";
    const std::string first = log_line(0, "INFO", "started"), last = log_line(500, "INFO", "stopped");
    std::string text = first + "\r\n";
    for (int i = 0; i < 20000; ++i) text += log_line(2 + i / 50, "DEBUG", "No handler matched but default handler present, added it.") + "\r\n";
    paths::atomic_write(source, text + last + "\r\n");
    const std::string tail = read_tail(source, 4096);
    CHECK(tail.find("\r\r\n") == std::string::npos);
    const auto lines = lines_of(tail);
    REQUIRE(lines.size() == 5);
    CHECK(lines[0].find("MiB: repeated entries folded]") != std::string::npos);
    CHECK(lines[1] == first + "\r");
    CHECK(lines[3] == "    [the entry above repeated 19999 more times, last at 2026-12-01 10:06:41,401]\r");
    CHECK(lines[4] == last + "\r");
}

TEST_CASE("a session's rotated files are read oldest first") {
    const private_files::TempDir folder("etvr-log-");
    const fs::path source = folder.path() / "eyetrackapp-1.log";
    paths::atomic_write(folder.path() / "eyetrackapp-1.log.2", "start\n");
    paths::atomic_write(folder.path() / "eyetrackapp-1.log.10", "before\n");
    paths::atomic_write(folder.path() / "eyetrackapp-1.log.1", "middle\n");
    paths::atomic_write(folder.path() / "eyetrackapp-1.log.bak", "not a rotation\n");
    paths::atomic_write(folder.path() / "eyetrackapp-2.log.1", "another session\n");
    paths::atomic_write(source, "newest\n");
    CHECK(read_tail(source) == "before\nstart\nmiddle\nnewest\n");
    CHECK_THROWS_AS(write_tail(folder.path() / "missing.log", folder.path() / "tail.txt"), fs::filesystem_error);
}

TEST_CASE("the previous log is the newest one that is not the current session's") {
    const private_files::TempDir folder("etvr-log-");
    const fs::path older = folder.path() / "eyetrackapp-20260101-000000.log", oldest = folder.path() / "eyetrackapp-20260102-000000.log",
                   current = folder.path() / "eyetrackapp-20260103-000000.log";
    const auto now = fs::file_time_type::clock::now();
    int age = 0;
    for (const fs::path& path : {current, older, oldest}) {
        paths::atomic_write(path, "x");
        fs::last_write_time(path, now - std::chrono::seconds(100 * age++));
    }
    paths::atomic_write(folder.path() / "other.log", "x");
    CHECK(previous_log(current, folder.path()) == older);
    CHECK(previous_log({}, folder.path()) == current);
    CHECK_FALSE(previous_log(current, folder.path() / "none"));
}

TEST_CASE("the notice shows its lead-ins as headings and keeps its words") {
    using Style = NoticeLine::Style;
    const std::string text =
        "Dataset agreement\n\nBy ticking both boxes you confirm:\n1. First statement.\n2. Second statement.\n\n"
        "Who we are. Fovea Labs LLC runs this.\n\nHow long we keep it. Our schedule.\n- Recordings: 365 days.";
    const auto lines = layout_notice(text, true);
    const std::vector<std::pair<Style, std::string>> expected = {
        {Style::Title, "Dataset agreement"},   {Style::Body, "By ticking both boxes you confirm:"},
        {Style::Item, "1. First statement."},  {Style::Item, "2. Second statement."},
        {Style::Heading, "Who we are"},        {Style::Body, "Fovea Labs LLC runs this."},
        {Style::Heading, "How long we keep it"}, {Style::Body, "Our schedule."},
        {Style::Item, "•  Recordings: 365 days."}};
    REQUIRE(lines.size() == expected.size());
    for (size_t i = 0; i < lines.size(); ++i) {
        CHECK(lines[i].style == expected[i].first);
        CHECK(lines[i].text == expected[i].second);
    }
    CHECK(layout_notice(text, false).size() == expected.size() - 1);
    // Without a second paragraph the only one is not a title
    REQUIRE(layout_notice("Current 18+ terms", false).size() == 1);
}

TEST_CASE("the bundled agreement is readable offline and its version is translated") {
    i18n::init("en");
    const auto notice = bundled_notice();
    REQUIRE(notice);
    CHECK(notice->text.find("support@fovea-labs.com") != std::string::npos);
    CHECK(version_label(notice->version) == "Agreement v3 · 24 Oct 2026");
    CHECK(version_label("dataset-2026-13-24-v3") == "Agreement dataset-2026-13-24-v3");
    i18n::init("de");
    for (const Json& entry : golden()["german_labels"]) CHECK(version_label(entry[0].get<std::string>()) == entry[1].get<std::string>());
    i18n::init("en");
}

TEST_CASE("JSON is spaced and escaped as Python writes it") {
    const Json value = {{"b", {1, 2.0, 1e-7, 1e22, 0.1}}, {"a", "é\n\"\x7f"}, {"c", nullptr}, {"d", Json::object()}, {"e", true}};
    // Not in the CHECK: MSVC reads the escapes of a raw string in a macro
    const char* const expected = R"({"a": "\u00e9\n\"\u007f", "b": [1, 2.0, 1e-07, 1e+22, 0.1], "c": null, "d": {}, "e": true})";
    CHECK(python_dumps(value) == expected);
    CHECK(python_dumps({{"a", "é"}}, false) == "{\"a\": \"é\"}");
}
