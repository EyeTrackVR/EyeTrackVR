#include "ui/fonts.hpp"

#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "core/log.hpp"
#include "core/paths.hpp"
#include "ui/native.hpp"

namespace etvr::fonts {

namespace {

const log::Logger logger("fonts");
namespace fs = std::filesystem;

enum Script { kCyrillic, kJapanese, kKorean, kChinese, kScripts };

// A font file by name, and the face to use in a collection (.ttc)
struct Face {
    const char* file;
    unsigned index = 0;
};
// The first one found is used
struct Candidates {
    std::vector<Face> regular, medium;
};

const Candidates& candidates(Script script) {
#if defined(_WIN32)
    static const Candidates table[kScripts] = {
        {{{"segoeui.ttf"}, {"tahoma.ttf"}, {"arial.ttf"}}, {{"seguisb.ttf"}}},
        {{{"YuGothR.ttc"}, {"meiryo.ttc"}, {"msgothic.ttc"}}, {{"YuGothM.ttc"}}},
        {{{"malgun.ttf"}, {"gulim.ttc"}}, {}},
        {{{"msyh.ttc"}, {"simhei.ttf"}, {"simsun.ttc"}}, {}},
    };
#elif defined(__APPLE__)
    static const Candidates table[kScripts] = {
        {{{"SFNS.ttf"}, {"HelveticaNeue.ttc"}, {"Arial.ttf"}, {"Arial Unicode.ttf"}}, {{"HelveticaNeue.ttc", 10}}},
        {{{"ヒラギノ角ゴシック W3.ttc"}, {"Hiragino Sans GB.ttc"}, {"Arial Unicode.ttf"}}, {{"ヒラギノ角ゴシック W5.ttc"}}},
        {{{"AppleSDGothicNeo.ttc"}, {"AppleGothic.ttf"}, {"Arial Unicode.ttf"}}, {{"AppleSDGothicNeo.ttc", 2}}},
        {{{"Hiragino Sans GB.ttc"}, {"STHeiti Light.ttc", 1}, {"Arial Unicode.ttf"}}, {{"STHeiti Medium.ttc", 1}}},
    };
#else
    // Noto Sans CJK holds one face per country: JP, KR, SC, TC, HK
    static const Candidates table[kScripts] = {
        {{{"NotoSans-Regular.ttf"}, {"DejaVuSans.ttf"}, {"LiberationSans-Regular.ttf"}, {"Ubuntu-R.ttf"}, {"FreeSans.ttf"},
          {"NotoSans[wght].ttf"}},
         {{"NotoSans-Medium.ttf"}, {"Ubuntu-M.ttf"}}},
        {{{"NotoSansCJK-Regular.ttc", 0},
          {"NotoSansCJKjp-Regular.otf"},
          {"NotoSansJP-Regular.otf"},
          {"ipagp.ttf"},
          {"TakaoPGothic.ttf"},
          {"VL-PGothic-Regular.ttf"},
          {"DroidSansFallbackFull.ttf"}},
         {{"NotoSansCJK-Medium.ttc", 0}, {"NotoSansCJKjp-Medium.otf"}}},
        {{{"NotoSansCJK-Regular.ttc", 1},
          {"NotoSansCJKkr-Regular.otf"},
          {"NotoSansKR-Regular.otf"},
          {"NanumGothic.ttf"},
          {"UnDotum.ttf"},
          {"DroidSansFallbackFull.ttf"}},
         {{"NotoSansCJK-Medium.ttc", 1}, {"NotoSansCJKkr-Medium.otf"}}},
        {{{"NotoSansCJK-Regular.ttc", 2},
          {"NotoSansCJKsc-Regular.otf"},
          {"NotoSansSC-Regular.otf"},
          {"wqy-microhei.ttc"},
          {"wqy-zenhei.ttc"},
          {"DroidSansFallbackFull.ttf"}},
         {{"NotoSansCJK-Medium.ttc", 2}, {"NotoSansCJKsc-Medium.otf"}}},
    };
#endif
    return table[script];
}

const std::vector<fs::path>& font_folders() {
#if defined(_WIN32)
    static const std::string windows = paths::env("SystemRoot");
    static const std::vector<fs::path> folders = {paths::from_utf8(windows.empty() ? "C:\\Windows" : windows) / "Fonts",
                                                  paths::from_utf8(paths::env("LOCALAPPDATA")) / "Microsoft" / "Windows" / "Fonts"};
#elif defined(__APPLE__)
    static const std::vector<fs::path> folders = {"/System/Library/Fonts", "/System/Library/Fonts/Supplemental", "/Library/Fonts",
                                                  paths::home_dir() / "Library" / "Fonts"};
#else
    static const std::vector<fs::path> folders = {"/usr/share/fonts", "/usr/local/share/fonts", "/run/host/fonts",
                                                  paths::home_dir() / ".local" / "share" / "fonts", paths::home_dir() / ".fonts"};
#endif
    return folders;
}

fs::path find_font(const std::string& name) {
#if defined(_WIN32) || defined(__APPLE__)
    // Asking the file system also matches names it spells with other Unicode forms
    for (const fs::path& folder : font_folders()) {
        std::error_code error;
        if (const fs::path file = folder / paths::from_utf8(name); fs::is_regular_file(file, error)) return file;
    }
    return {};
#else
    // Distributions keep the same fonts in different folders
    static const std::map<std::string, fs::path> files = [] {
        std::map<std::string, fs::path> found;
        for (const fs::path& folder : font_folders()) {
            std::error_code error;
            fs::recursive_directory_iterator it(folder, fs::directory_options::skip_permission_denied, error), end;
            for (; !error && it != end; it.increment(error)) found.try_emplace(paths::to_utf8(it->path().filename()), it->path());
        }
        return found;
    }();
    const auto file = files.find(name);
    return file == files.end() ? fs::path() : file->second;
#endif
}

uint32_t read_be32(const unsigned char* p) {
    return static_cast<uint32_t>(p[0]) << 24 | static_cast<uint32_t>(p[1]) << 16 | static_cast<uint32_t>(p[2]) << 8 | p[3];
}

// CUI always takes the first face of a collection, so the one wanted is put there, in our private copy
bool select_face(native::Mapping& file, unsigned index) {
    constexpr size_t kOffsets = 12;
    if (file.size < kOffsets + 4 || std::memcmp(file.data, "ttcf", 4) != 0) return index == 0;
    if (index >= read_be32(file.data + 8) || kOffsets + 4 * (index + size_t{1}) > file.size) return false;
    if (index > 0) std::memcpy(file.data + kOffsets, file.data + kOffsets + 4 * size_t{index}, 4);
    return true;
}

const native::Mapping* open_face(const Face& face) {
    static std::map<std::pair<std::string, unsigned>, native::Mapping> open;
    const auto key = std::make_pair(std::string(face.file), face.index);
    if (const auto known = open.find(key); known != open.end()) return known->second.data ? &known->second : nullptr;
    native::Mapping mapping{nullptr, 0};
    if (const fs::path file = find_font(face.file); !file.empty()) {
        if (auto mapped = native::map_file(file); mapped && select_face(*mapped, face.index)) mapping = *mapped;
    }
    const native::Mapping& kept = open.emplace(key, mapping).first->second;
    return kept.data ? &kept : nullptr;
}

cui_font load_first(cui_ctx* ctx, const std::vector<Face>& faces) {
    for (const Face& face : faces) {
        if (const native::Mapping* file = open_face(face)) {
            const cui_font font = cui_font_load_memory(ctx, file->data, file->size, false);
            if (font >= 0) return font;
        }
    }
    return -1;
}

// Per CUI context, in its own storage so it goes with it
struct Loaded {
    bool done;
    bool preferred[kScripts];
    cui_font regular[kScripts];
    char language[16];
};

void prefer(cui_ctx* ctx, Loaded& loaded, Script script) {
    if (loaded.regular[script] < 0 || std::exchange(loaded.preferred[script], true)) return;
    const cui_font regular = loaded.regular[script], found = load_first(ctx, candidates(script).medium);
    const cui_font medium = found >= 0 ? found : regular;
    for (const cui_font base : {CUI_FONT_BODY, CUI_FONT_MONO}) cui_font_add_fallback(ctx, base, regular);
    for (const cui_font base : {CUI_FONT_MEDIUM, CUI_FONT_DISPLAY}) cui_font_add_fallback(ctx, base, medium);
}

}  // namespace

void load(cui_ctx* ctx, std::string_view language) {
    auto& loaded = *static_cast<Loaded*>(cui_state(ctx, 0xE7F00001u, sizeof(Loaded)));
    if (!std::exchange(loaded.done, true)) {
        // CUI looks through these last, in this order
        for (const Script script : {kCyrillic, kJapanese, kChinese, kKorean}) {
            loaded.regular[script] = load_first(ctx, candidates(script).regular);
            static constexpr const char* kNames[] = {"Cyrillic", "Japanese", "Korean", "Chinese"};
            if (loaded.regular[script] < 0) logger.warning("No system font for {} text was found", kNames[script]);
        }
        prefer(ctx, loaded, kCyrillic);  // the others have Cyrillic too, but as wide as their own characters
    } else if (language == loaded.language) {
        return;
    }
    loaded.language[language.copy(loaded.language, sizeof loaded.language - 1)] = 0;
    if (language == "ja") prefer(ctx, loaded, kJapanese);
    if (language == "ko") prefer(ctx, loaded, kKorean);
    if (language == "zh") prefer(ctx, loaded, kChinese);
}

}  // namespace etvr::fonts
