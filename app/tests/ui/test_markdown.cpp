#include <algorithm>

#include "doctest.h"
#include "ui/confetti.hpp"
#include "ui/markdown.hpp"
#include "ui/shot.hpp"

using namespace etvr;
using markdown::prepare;
using test::Shot;

namespace {
const std::string kRepo = "https://github.com/EyeTrackVR/EyeTrackVR";
// As the GitHub API returns a release's body: Windows line ends, generated sections
const std::string kNotes =
    "<!-- Release notes generated using configuration in .github/release.yml -->\r\n"
    "## What's Changed\r\n"
    "* Pro gui retheme by @prohurtz in " +
    kRepo +
    "/pull/154\r\n"
    "- Added **Babble** mouth tracking\r\n"
    "\r\n"
    "\r\n"
    "**Full Changelog**: " +
    kRepo +
    "/compare/EyeTrackApp-0.3.0...EyeTrackApp-3.1.0\r\n"
    "\r\n"
    "Happy Holidays!";
}  // namespace

TEST_CASE("release notes get short links and keep their lines") {
    CHECK(prepare(kNotes) ==
          "## What's Changed\n\n"
          "- Pro gui retheme by [@prohurtz](https://github.com/prohurtz) in [#154](" +
              kRepo +
              "/pull/154)  \n"
              "- Added **Babble** mouth tracking  \n\n"
              "**Full Changelog**: [EyeTrackApp-0.3.0...EyeTrackApp-3.1.0](" +
              kRepo + "/compare/EyeTrackApp-0.3.0...EyeTrackApp-3.1.0)  \n\nHappy Holidays!");
}

TEST_CASE("only web addresses become links") {
    CHECK(prepare("[the page](https://example.com/a_(b)).") == "[the page](https://example.com/a_(b)).");
    CHECK(prepare("see https://example.com/x, then") == "see <https://example.com/x>, then");
    CHECK(prepare("<https://example.com/y>") == "<https://example.com/y>");
    CHECK(prepare("[local](docs/readme.md) [script](javascript:alert(1))") == "local script");
    CHECK(prepare(kRepo + "/commit/0123456789abcdef " + kRepo + "/issues/7") ==
          "[0123456](" + kRepo + "/commit/0123456789abcdef) [#7](" + kRepo + "/issues/7)");
    CHECK(prepare("mail someone@example.com about @types/node") == "mail someone@example.com about @types/node");
    CHECK(prepare("[by @me](https://example.com/z)") == "[by @me](https://example.com/z)");
}

TEST_CASE("HTML is dropped and its text kept") {
    CHECK(prepare("<details><summary>More</summary>\n<img src=\"https://example.com/a.png\" width=\"20\"/>\n</details>") == "More");
    CHECK(prepare("one<br/>two") == "one<br>two");
    CHECK(prepare("![a badge](https://example.com/badge.svg) ![](https://example.com/x.png)") ==
          "[a badge](https://example.com/badge.svg)");
    CHECK(prepare("a < b and 3 > 2") == "a < b and 3 > 2");
}

TEST_CASE("code is shown as written") {
    CHECK(prepare("`<b> @user`") == "`<b> @user`");
    CHECK(prepare("```python\n@decorated  \n    <b>\n```\nafter") == "```python\n@decorated  \n    <b>\n```\n\nafter");
}

TEST_CASE("alerts, rules and lists") {
    CHECK(prepare("> [!WARNING]\n> careful") == "> **Warning**  \n> careful");
    CHECK(prepare("text\n---\nmore") == "text  \n\n---\n\nmore");  // a rule, not a heading
    CHECK(prepare("- one\n  - inner\n  more\n- two\nafter") == "- one  \n  - inner  \n  more  \n- two  \n\nafter");
    CHECK(prepare("").empty());
    CHECK(prepare("\n\n<!-- nothing -->\n").empty());
}

TEST_CASE("long notes end at a line") {
    std::string notes;
    for (int n = 0; n < 100; n++) notes += "- line " + std::to_string(n) + "\n";
    const std::string cut = markdown::shorten(notes, 200);
    const std::string kept = cut.substr(0, cut.size() - 5);
    CHECK(cut == kept + "\n\n…");
    CHECK(kept.size() <= 200);
    CHECK(notes.compare(0, kept.size() + 1, kept + "\n") == 0);  // whole lines only
    CHECK(markdown::shorten(notes, notes.size()) == notes);
    CHECK(markdown::shorten("ééé", 3) == "é\n\n…");
}

TEST_CASE("notes and confetti pictures") {
    const std::string notes = prepare(kNotes +
                                      "\n\n### Fixes\n1. First with `code`\n2. Second\n   more of it\n- [ ] open\n- [x] done\n  - nested\n\n"
                                      "> [!NOTE]\n> Read *this*\n\n---\n| Name | Value |\n| --- | --- |\n| one | 1 |\n\n"
                                      "```\nraw **text**\n```\nLine one\nline two <b>bold</b> ~~gone~~");
    for (const bool light : {false, true}) {
        Shot shot({.width = 560, .height = 700, .light = light, .scale = 2});
        Confetti confetti(7);
        const Shot::Build build = [&](cui_ctx* ctx) {
            const auto page = ui::stack(ctx, {.width = CUI_FILL, .height = CUI_FILL});
            confetti.frame(ctx);
            const auto column = ui::column(ctx, {.width = CUI_FILL, .pad = 20});
            markdown::view(ctx, "notes", notes);
        };
        shot.frames(build, 5);
        shot.keep(light ? "markdown-light" : "markdown-dark");
        confetti.burst();
        shot.frames(build, 40);
        shot.keep(light ? "confetti-light" : "confetti-dark");
    }
}

TEST_CASE("confetti flies up, falls and is gone") {
    Confetti confetti(1);
    confetti.launch(700, 500);
    CHECK(confetti.pieces().size() == Confetti::kPieces);
    double highest = 500, seconds = 0;
    while (confetti.active() && seconds < 10) {
        confetti.step(0.016, 500);
        seconds += 0.016;
        for (const auto& piece : confetti.pieces()) highest = std::min(highest, piece.y);
    }
    CHECK(seconds <= Confetti::kLifeS + 0.1);
    CHECK(highest < 250);  // it reached the upper half
    confetti.launch(700, 500);
    confetti.stop();
    CHECK_FALSE(confetti.active());
}
