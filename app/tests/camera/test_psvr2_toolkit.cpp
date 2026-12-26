// The PSVR2 Toolkit camera source
#include <algorithm>
#include <atomic>
#include <cstring>
#include <fstream>
#include <thread>

#include "camera/net_golden.hpp"
#include "camera/psvr2_toolkit.hpp"
#include "core/clock.hpp"
#include "core/log.hpp"
#include "doctest.h"
#include "platform/private_files.hpp"
#include "platform/process.hpp"

using namespace etvr;
using namespace etvr::psvr2;

namespace {

// Both eyes: each half a flat grey, with a bright line along the top
cv::Mat picture(int left = 40, int right = 200) {
    cv::Mat image(kHeight, kWidth, CV_8UC1, cv::Scalar(left));
    image.colRange(kWidth / 2, kWidth).setTo(right);
    image.rowRange(0, 5).setTo(255);
    return image;
}

// The driver's side: the memory it makes and how it writes to it
struct Toolkit {
    private_files::TempDir dir{"etvr-psvr2-"};
    std::string name;
    std::unique_ptr<SharedMemory> memory;
    std::error_code error;  // instead of opening
    int opened = 0;

    explicit Toolkit(size_t size = kImagesEnd + 0x2000) {
        static std::atomic<int> count{0};
        name = os::kIsWindows ? "etvr-test-psvr2-" + std::to_string(process::current_pid()) + "-" + std::to_string(++count)
                              : (dir.path() / "share").string();
        std::error_code failure;
        memory = SharedMemory::create(name, size, failure);
        REQUIRE(memory);
    }
    void add(size_t offset, uint32_t n = 1) { memory->store_u32(offset, memory->load_u32(offset) + n); }
    void gaze() { add(kGazeCounter); }
    void write(const cv::Mat& image = picture(), const char* magic = "VI", uint16_t type = kEyePictureType, uint32_t total = kPictureBytes) {
        uint8_t* slot = memory->writable_data() + kImages + memory->load_u32(kImageCounter) % kSlots * kSlotBytes;
        const uint16_t version = 1;
        std::memcpy(slot, magic, 2);
        std::memcpy(slot + 2, &version, 2);
        std::memcpy(slot + 4, &total, 4);
        std::memcpy(slot + 16, &type, 2);
        std::memcpy(slot + kHeaderBytes, image.data, image.total());
        add(kImageCounter);
    }
    Psvr2ReaderDeps deps(bool installed = true) {
        Psvr2ReaderDeps deps;
        deps.open_memory = [this](std::error_code& failure) -> std::unique_ptr<SharedMemory> {
            ++opened;
            if (error) return failure = error, nullptr;
            return SharedMemory::open(name, 0, failure);
        };
        deps.installed = [installed] { return installed; };
        deps.is_supported = true;
        deps.retry_s = 0.01;
        deps.quiet_s = 0.05;
        return deps;
    }
};

const Event kNever;

struct LogLines {
    std::vector<std::string> warnings, infos;
    LogLines() {
        log::set_sink([this](log::Level level, std::string_view, std::string_view text) {
            (level == log::Level::Warning ? warnings : infos).emplace_back(text);
        });
    }
    ~LogLines() { log::set_sink(nullptr); }
};

Psvr2Problem problem_after(Psvr2Reader& reader, const std::function<void()>& tick = [] {}) {
    const double deadline = now_s() + 0.2;
    while (now_s() < deadline) {
        tick();
        CHECK_FALSE(reader.read(0.01, kNever));
    }
    return reader.problem();
}

bool same(const cv::Mat& a, const cv::Mat& b) { return a.size() == b.size() && a.type() == b.type() && cv::norm(a, b, cv::NORM_INF) == 0; }

Config saved(CaptureSource source, const char* mode = "bigscreen", const char* variant = "PSVR", bool wizard_done = true) {
    Config config;
    config.settings.gui_setup_mode = mode;
    config.settings.gui_model_variant = variant;
    config.settings.gui_setup_wizard_done = wizard_done;
    config.left_eye.capture_source = config.right_eye.capture_source = std::move(source);
    return config;
}

}  // namespace

TEST_CASE("a picture comes as the headset sent it") {
    Toolkit toolkit;
    Psvr2Reader reader(toolkit.deps());
    CHECK_FALSE(reader.read(0, kNever));
    const double before = now_s();
    toolkit.write();
    const auto item = reader.read(0.5, kNever);
    REQUIRE(item);
    CHECK(same(item->gray, picture()));
    CHECK((before <= item->capture_ts && item->capture_ts <= now_s()));
    CHECK(reader.problem() == Psvr2Problem::None);
}

TEST_CASE("the newest picture wins and comes once") {
    Toolkit toolkit;
    Psvr2Reader reader(toolkit.deps());
    reader.read(0, kNever);
    for (int shade = 1; shade < 13; ++shade) toolkit.write(picture(shade));  // more than the ring holds
    CHECK(reader.read(0.5, kNever).value().gray.at<uint8_t>(100, 0) == 12);
    CHECK_FALSE(reader.read(0, kNever));
}

TEST_CASE("a picture left by a stopped driver is not used") {
    Toolkit toolkit;
    toolkit.write();
    CHECK_FALSE(Psvr2Reader(toolkit.deps()).read(0.02, kNever));
}

TEST_CASE("any counter value stays inside the memory") {
    for (const uint32_t count : {0u, 1u, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu}) {
        Toolkit toolkit;
        toolkit.memory->store_u32(kImageCounter, count);
        Psvr2Reader reader(toolkit.deps());
        reader.read(0, kNever);
        toolkit.write();
        toolkit.write();
        CHECK(reader.read(0.5, kNever));
    }
}

TEST_CASE("a picture overwritten while it was read is dropped") {
    CHECK(picture_intact(5, 5));
    CHECK(picture_intact(5, 11));
    CHECK_FALSE(picture_intact(5, 12));
    CHECK(picture_intact(0xFFFFFFFF, 5));
    CHECK_FALSE(picture_intact(0xFFFFFFFF, 6));
    CHECK_FALSE(picture_intact(5, 1));  // restarted
}

TEST_CASE("the header is read as Python reads it") {
    const Header header = parse_header(from_hex(golden()["psvr2_header"]));
    CHECK((header.version == 3 && header.total_size == 80256 && header.headset_time_us == 4000000001u && header.unknown == 77));
    CHECK(header_problem(header).empty());
    Header other;
    other.magic[0] = 'X';
    other.magic[1] = 1;
    other.version = 2;
    other.type = 11;
    CHECK(header_problem(other) == golden()["psvr2_problem"].get<std::string>());
}

TEST_CASE("an odd size in the header is logged once and never used") {
    Toolkit toolkit;
    const LogLines lines;
    Psvr2Reader reader(toolkit.deps());
    reader.read(0, kNever);
    for (int i = 0; i < 3; ++i) {
        toolkit.write(picture(), "VI", kEyePictureType, 0xFFFFFFFF);
        CHECK(reader.read(0.5, kNever).value().gray.size() == cv::Size(400, 200));
    }
    REQUIRE(lines.warnings.size() == 1);
    CHECK(lines.warnings[0].find("4294967295 bytes") != std::string::npos);
}

TEST_CASE("missing memory is explained once and retried") {
    const struct {
        std::errc error;
        bool installed;
        Psvr2Problem problem;
    } cases[] = {
        {std::errc::no_such_file_or_directory, false, Psvr2Problem::NoToolkit},
        {std::errc::no_such_file_or_directory, true, Psvr2Problem::NotRunning},
        {std::errc::permission_denied, true, Psvr2Problem::Blocked},
        {std::errc::io_error, true, Psvr2Problem::NotRunning},
    };
    for (const auto& c : cases) {
        Toolkit toolkit;
        const LogLines lines;
        toolkit.error = std::make_error_code(c.error);
        Psvr2Reader reader(toolkit.deps(c.installed));
        CHECK(problem_after(reader) == c.problem);
        CHECK(toolkit.opened > 2);
        CHECK(lines.warnings.size() == 1);

        toolkit.error.clear();  // the Toolkit comes up
        reader.read(0.02, kNever);
        toolkit.write();
        CHECK(reader.read(0.5, kNever));
        CHECK(reader.problem() == Psvr2Problem::None);
    }
}

TEST_CASE("memory that is too small is refused") {
    Toolkit toolkit(4096);
    Psvr2Reader reader(toolkit.deps());
    CHECK(problem_after(reader) == Psvr2Problem::Incompatible);
    CHECK(toolkit.opened > 1);
}

TEST_CASE("an unknown picture header is an incompatible version") {
    for (const auto& [magic, type] : {std::pair("XX", kEyePictureType), std::pair("VI", uint16_t{11})}) {
        Toolkit toolkit;
        Psvr2Reader reader(toolkit.deps());
        CHECK(problem_after(reader, [&, m = magic, t = type] { toolkit.write(picture(), m, t); }) == Psvr2Problem::Incompatible);
    }
}

TEST_CASE("gaze without pictures points at the jailbreak") {
    Toolkit toolkit;
    const LogLines lines;
    Psvr2Reader reader(toolkit.deps());
    CHECK(problem_after(reader, [&] { toolkit.gaze(); }) == Psvr2Problem::NoPictures);
    CHECK(lines.warnings.at(0).find("not jailbroken") != std::string::npos);
}

TEST_CASE("silence lets go of the memory and connects again") {
    Toolkit toolkit;
    const LogLines lines;
    Psvr2Reader reader(toolkit.deps());
    reader.read(0, kNever);
    toolkit.write();
    CHECK(reader.read(0.5, kNever));
    CHECK(problem_after(reader) == Psvr2Problem::NoPictures);
    CHECK(toolkit.opened > 1);
    CHECK(lines.warnings.at(0).find("off or not worn") != std::string::npos);

    toolkit.memory->store_u32(kImageCounter, 0);  // SteamVR restarted: counting from 0 again
    std::optional<Psvr2Picture> item;
    const double deadline = now_s() + 2;
    while (!item && now_s() < deadline) {
        toolkit.write(picture(77));
        item = reader.read(0.01, kNever);
    }
    REQUIRE(item);
    CHECK(item->gray.at<uint8_t>(100, 0) == 77);
    CHECK(reader.problem() == Psvr2Problem::None);
    CHECK(std::count_if(lines.infos.begin(), lines.infos.end(),
                        [](const std::string& line) { return line.find("eye pictures arriving") != std::string::npos; }) == 2);
}

TEST_CASE("other systems are told Windows only") {
    Toolkit toolkit;
    auto deps = toolkit.deps();
    deps.is_supported = false;
    Psvr2Reader reader(deps);
    CHECK(problem_after(reader) == Psvr2Problem::NotSupported);
    CHECK(toolkit.opened == 0);
}

TEST_CASE("a cancel ends the wait at once") {
    Toolkit toolkit;
    toolkit.error = std::make_error_code(std::errc::no_such_file_or_directory);
    auto deps = toolkit.deps();
    deps.retry_s = 30;
    Psvr2Reader reader(deps);
    Event cancelled;
    std::thread canceller([&] {
        sleep_s(0.03);
        cancelled.set();
    });
    const double started = now_s();
    CHECK_FALSE(reader.read(30, cancelled));
    CHECK(now_s() - started < 5);
    canceller.join();
}

TEST_CASE("the Toolkit's folder note") {
    const private_files::TempDir dir("etvr-toolkit-");
    const std::vector<std::string> temp{"", paths::to_utf8(dir.path())};
    std::vector<std::string> looked_at;
    const auto is_folder = [&](const std::string& path) { return looked_at.push_back(path), path == "C:\\Toolkit\\bin"; };
    CHECK_FALSE(toolkit_installed(temp, is_folder));
    const auto note = [&](std::string_view text) {
        std::ofstream(dir.path() / "psvr2tk_capi_path.txt", std::ios::binary) << text;
        looked_at.clear();
        return toolkit_installed(temp, is_folder);
    };
    CHECK(note(" C:\\Toolkit\\bin\r\n"));
    CHECK_FALSE(note("C:\\gone"));
    CHECK_FALSE(note(""));
    CHECK_FALSE(note(std::string_view("C:\\Toolkit\\bin\0b", 16)));
    CHECK_FALSE(note("\\\\server\\share"));  // looking there would sign in to that server
    CHECK(looked_at.empty());
}

TEST_CASE("a PSVR2 setup without a usable source is fixed, a chosen source is kept") {
    const auto text = [](const char* address) { return CaptureSource(std::string(address)); };
    const std::vector<CaptureSource> replaced{std::monostate{}, text(""), text("http://127.0.0.1/"), text("http://127.0.0.1"), text("127.0.0.1"),
                                              text("http://localhost/"), text("http://ETVR-Left.local/"), text("etvr-right.local"),
                                              text(" HTTPS://etvr.LOCAL ")};
    const std::vector<CaptureSource> kept{0, 2, text("0"), text("COM5"), text("uvc:Pimax Eye@usb"), text("http://127.0.0.1:8080/"),
                                          text("http://127.0.0.1/stream"), text("http://localhost:81"), text("http://192.168.1.20/"),
                                          text("http://127.0.0.11/"), text("http://my-etvr.local/"), text("http://ETVR-Left.local:81/stream"),
                                          text("etvr.x.local"), text("etvr"), text("C:/eyes.mp4"), text(kSource)};
    for (const auto& source : replaced) {
        const private_files::TempDir dir("etvr-psvr2-");
        ConfigStore store(dir.path());
        store.edit([&](Config& config) { config = saved(source); });
        INFO(source_text(source));
        CHECK_FALSE(is_psvr2_source(source));
        CHECK(fix_saved_source(store, true));
        ConfigStore loaded(dir.path());
        loaded.load();
        CHECK(loaded.get()->left_eye.capture_source == text(kSource));
        CHECK(loaded.get()->right_eye.capture_source == text(kSource));
    }
    for (const auto& source : kept) {
        const private_files::TempDir dir("etvr-psvr2-");
        ConfigStore store(dir.path());
        store.edit([&](Config& config) { config = saved(source); });
        INFO(source_text(source));
        CHECK_FALSE(fix_saved_source(store, true));
        CHECK(store.get()->left_eye.capture_source == source);
        CHECK_FALSE(paths::fs::exists(store.file()));
    }
}

TEST_CASE("other setups are left alone, and the list entry is for PSVR2 mode on Windows") {
    const CaptureSource local = std::string("http://127.0.0.1/");
    CHECK_FALSE(wants_autofill(saved(local, "bigscreen", "BSB"), true));
    CHECK_FALSE(wants_autofill(saved(local, "etvr"), true));
    CHECK_FALSE(wants_autofill(saved(local), false));
    const private_files::TempDir dir("etvr-psvr2-");
    ConfigStore store(dir.path());
    store.edit([](Config& config) { config = saved(std::monostate{}, "bigscreen", "PSVR", false); });
    CHECK_FALSE(fix_saved_source(store, true));  // the setup wizard fills it in

    CHECK(dropdown_sources(true) == std::vector<std::pair<std::string, std::string>>{{kLabel, kSource}});
    CHECK(dropdown_sources(false).empty());
    CHECK(dropdown_labels(saved({}, "bigscreen", "psvr_large").settings, true) == std::vector<std::string>{kLabel});
    CHECK(dropdown_labels(saved({}, "bigscreen", "BSB").settings, true).empty());
    CHECK(dropdown_labels(saved({}).settings, false).empty());
    CHECK(is_psvr2_source(std::string(" PSVR2:// ")));
}
