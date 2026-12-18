# Release notes: GitHub's Markdown as the update window shows it

import tkinter as tk

import pytest

from utils import markdown_text
from utils.markdown_text import Span, inline, parse

REPO = "https://github.com/EyeTrackVR/EyeTrackVR"
# As the GitHub API returns a release's body: Windows line ends, generated sections
NOTES = (
    "<!-- Release notes generated using configuration in .github/release.yml -->\r\n"
    "## What's Changed\r\n"
    f"* Pro gui retheme by @prohurtz in {REPO}/pull/154\r\n"
    "- Added **Babble** mouth tracking\r\n"
    "\r\n"
    "\r\n"
    f"**Full Changelog**: {REPO}/compare/EyeTrackApp-0.3.0...EyeTrackApp-3.1.0\r\n"
    "\r\n"
    "Happy Holidays!"
)


def texts(spans):
    return [span.text for span in spans]


def plain(block):
    return "".join(texts(block.spans))


def test_release_notes_become_headings_bullets_and_links():
    heading, first, second, gap, changelog, _gap, greeting = parse(NOTES)
    assert (heading.kind, heading.level, plain(heading)) == ("heading", 2, "What's Changed")
    assert all(span.bold for span in heading.spans)

    assert (first.kind, first.marker, second.marker) == ("item", "•", "•")
    assert texts(first.spans) == ["Pro gui retheme by ", "@prohurtz", " in ", "#154"]
    assert [span.href for span in first.spans] == ["", "https://github.com/prohurtz", "", f"{REPO}/pull/154"]
    assert [(span.text, span.bold) for span in second.spans] == [
        ("Added ", False),
        ("Babble", True),
        (" mouth tracking", False),
    ]

    assert gap.kind == "gap"  # however many blank lines
    assert texts(changelog.spans) == ["Full Changelog", ": ", "EyeTrackApp-0.3.0...EyeTrackApp-3.1.0"]
    assert changelog.spans[2].href == f"{REPO}/compare/EyeTrackApp-0.3.0...EyeTrackApp-3.1.0"
    assert (greeting.kind, plain(greeting)) == ("text", "Happy Holidays!")
    assert "\r" not in "".join(plain(block) for block in parse(NOTES))


def test_emphasis_code_and_what_is_neither():
    assert inline("a *b* **c** ***d*** ~~e~~ `f*g*`") == [
        Span("a "),
        Span("b", italic=True),
        Span(" "),
        Span("c", bold=True),
        Span(" "),
        Span("d", bold=True, italic=True),
        Span(" "),
        Span("e", strike=True),
        Span(" "),
        Span("f*g*", code=True),
    ]
    assert inline("**bold with *italic* inside**") == [
        Span("bold with ", bold=True),
        Span("italic", bold=True, italic=True),
        Span(" inside", bold=True),
    ]
    # Names, sums and escapes are not emphasis
    for text in ("gui_update_beta and next_eye_gaze", "2 * 3 * 4", "a ** b", "snake_case_"):
        assert inline(text) == [Span(text)]
    assert texts(inline(r"\*stars\* &amp; R&D")) == ["*", "stars", "*", " & R&D"]


def test_links_open_only_web_addresses():
    named, dot = inline("[the page](https://example.com/a_(b)).")
    assert (named.text, named.href, dot.text) == ("the page", "https://example.com/a_(b)", ".")
    assert inline("see https://example.com/x, then")[1] == Span("https://example.com/x", href="https://example.com/x")
    assert inline("<https://example.com/y>") == [Span("https://example.com/y", href="https://example.com/y")]
    assert inline("[local](docs/readme.md) [script](javascript:alert(1))")[0] == Span("local")
    assert all(not span.href for span in inline("[local](docs/readme.md) [script](javascript:alert(1))"))
    # A commit and an issue read as GitHub shows them; mail and packages are not people
    assert texts(inline(f"{REPO}/commit/0123456789abcdef {REPO}/issues/7")) == ["0123456", " ", "#7"]
    assert all(not span.href for span in inline("mail someone@example.com about @types/node"))


def test_html_is_dropped_and_its_text_kept():
    blocks = parse('<details><summary>More</summary>\n<img src="https://example.com/a.png" width="20"/>\n</details>')
    assert [plain(block) for block in blocks] == ["More"]
    assert texts(inline("one<br>two")) == ["one", "\n", "two"]
    assert texts(inline("![a badge](https://example.com/badge.svg) ![](https://example.com/x.png)")) == ["a badge", " "]


def test_lists_nest_number_and_continue():
    blocks = parse(
        "- one\n  - inner\n    - innermost\n  more of one\n\n- two\n1. first\n10) tenth\n- [ ] open\n- [x] done\n\nafter"
    )
    items = [(block.level, block.marker, plain(block)) for block in blocks if block.kind == "item"]
    assert items == [
        (0, "•", "one"),
        (1, "•", "inner"),
        (2, "•", "innermost"),
        (0, "", "more of one"),
        (0, "•", "two"),
        (0, "1.", "first"),
        (0, "10)", "tenth"),
        (0, "☐", "open"),
        (0, "☑", "done"),
    ]
    assert (blocks[-1].kind, plain(blocks[-1])) == ("text", "after")


def test_other_blocks():
    blocks = parse(
        "# Title #\n> [!WARNING]\n> careful *now*\n\n---\n* * *\n```python\ndef f():\n    return '**x**'\n```\n"
        "| Name | Value |\n| --- | :-: |\n| one | 1 |\n~~~\nopen ended"
    )
    assert [block.kind for block in blocks] == [
        "heading",
        "quote",
        "quote",
        "gap",
        "rule",
        "rule",
        "code",
        "text",
        "text",
        "code",
    ]
    assert (blocks[0].level, plain(blocks[0]), plain(blocks[1]), plain(blocks[2])) == (
        1,
        "Title",
        "Warning",
        "careful now",
    )
    assert blocks[6].spans == (Span("def f():\n    return '**x**'"),)  # code is shown as written
    assert plain(blocks[7]) == "Name   Value" and all(span.bold for span in blocks[7].spans)  # the table's header
    assert plain(blocks[8]) == "one   1"
    assert plain(blocks[9]) == "open ended"
    assert parse("") == [] and parse("\n\n<!-- nothing -->\n") == []


def test_long_notes_end_at_a_line():
    notes = "\n".join(f"- line {n}" for n in range(100))
    short = markdown_text.shorten(notes, 200)
    assert len(short) <= 203 and short.endswith("\n\n…")
    assert short[:-3] + "\n" == notes[: len(short) - 2]  # whole lines only
    assert markdown_text.shorten(notes, len(notes)) == notes


@pytest.fixture
def widget():
    try:
        root = tk.Tk()
    except tk.TclError:
        pytest.skip("no display")
    root.withdraw()
    yield tk.Text(root, **markdown_text.text_style())
    root.destroy()


def test_the_widget_shows_formatted_text(widget):
    markdown_text.render(widget, NOTES + "\r\n\r\n1. `code` here\r\n\r\n```\r\nraw **text**\r\n```")
    shown = widget.get("1.0", "end-1c")
    assert shown.splitlines()[:3] == [
        "What's Changed",
        "•\tPro gui retheme by @prohurtz in #154",
        "•\tAdded Babble mouth tracking",
    ]
    assert "Full Changelog: EyeTrackApp-0.3.0...EyeTrackApp-3.1.0" in shown
    assert shown.endswith("1.\tcode here\n\nraw **text**")
    assert "**Full" not in shown and "\r" not in shown and "#" not in shown.splitlines()[0]
    assert str(widget.cget("state")) == "disabled"

    def font_at(needle):
        index = widget.search(needle, "1.0")
        tag = next(tag for tag in widget.tag_names(index) if tag.startswith("font_"))
        return widget.tk.call("font", "actual", widget.tag_cget(tag, "font"))

    def option(font, name):
        return font[font.index(name) + 1]

    assert option(font_at("Babble"), "-weight") == "bold"
    assert option(font_at("mouth"), "-weight") == "normal"
    assert option(font_at("What's"), "-weight") == "bold"
    assert option(font_at("mouth"), "-family") != option(font_at("code here"), "-family")  # not typewriter text

    # Each link knows its own address
    assert "link" in widget.tag_names(widget.search("#154", "1.0"))
    assert markdown_text.link_at(widget, widget.search("#154", "1.0")) == f"{REPO}/pull/154"
    assert markdown_text.link_at(widget, widget.search("@prohurtz", "1.0")) == "https://github.com/prohurtz"
    assert markdown_text.link_at(widget, widget.search("retheme", "1.0")) == ""

    # A second render starts clean
    markdown_text.render(widget, "plain")
    assert widget.get("1.0", "end-1c") == "plain"
    assert markdown_text.link_at(widget, "1.0") == ""
    assert not [tag for tag in widget.tag_names() if tag.startswith("link_")]
