# GitHub-flavoured Markdown, as release notes use it, shown in a Tk Text widget

from __future__ import annotations

import html
import math
import re
import tkinter as tk
import tkinter.font as tkfont
import webbrowser
from dataclasses import dataclass, replace

from ui_theme import color


@dataclass(frozen=True)
class Span:
    text: str
    bold: bool = False
    italic: bool = False
    code: bool = False
    strike: bool = False
    href: str = ""


@dataclass(frozen=True)
class Block:
    kind: str  # heading, text, item, quote, code, rule or gap
    spans: tuple[Span, ...] = ()
    level: int = 0  # heading: 1 to 6. item: nesting, from 0
    marker: str = ""  # an item's bullet or number; "" for a further line of the item above


GAP = Block("gap")
RULE = Block("rule")

_COMMENT = re.compile(r"<!--.*?-->", re.S)
_FENCE = re.compile(r"^ {0,3}(`{3,}|~{3,})")
_HEADING = re.compile(r"^ {0,3}(#{1,6})[ \t]+(.*?)(?:[ \t]+#+)?[ \t]*$")
_RULE = re.compile(r"^ {0,3}([-*_])(?:[ \t]*\1){2,}[ \t]*$")
_ITEM = re.compile(r"^( *)([-*+]|\d{1,9}[.)])[ \t]+(.*)$")
_TASK = re.compile(r"^\[([ xX])\][ \t]+")
_QUOTE = re.compile(r"^ {0,3}>[ \t]?(.*)$")
_ALERT = re.compile(r"^\[!(NOTE|TIP|IMPORTANT|WARNING|CAUTION)\]\s*$")
_TABLE_RULE = re.compile(r"^\s*\|?\s*:?-+:?\s*(?:\|\s*:?-+:?\s*)*\|?\s*$")

# An address in (...): no spaces, and brackets only in pairs
_TARGET = r"(?:[^()\s]|\([^()\s]*\))"
_INLINE = re.compile(
    r"\\(?P<escaped>[!-/:-@\[-`{-~])"
    r"|(?P<tick>`+)(?P<code>.+?)(?P=tick)(?!`)"
    rf"|!\[(?P<alt>[^\]]*)\]\((?P<image>{_TARGET}+)(?:\s+\"[^\"]*\")?\)"
    rf"|\[(?P<label>(?:[^\[\]]|\[[^\]]*\])+)\]\((?P<href>{_TARGET}*)(?:\s+\"[^\"]*\")?\)"
    r"|<(?P<auto>https?://[^>\s]+)>"
    r"|(?P<url>https?://[^\s<>\"`]+)"
    r"|(?P<br><br\s*/?>)"
    r"|(?P<html></?[A-Za-z][^<>]*>)"
    r"|(?<![\w@/.])@(?P<user>[A-Za-z\d](?:[A-Za-z\d-]{0,37}[A-Za-z\d])?)(?![\w@/-])"
    r"|\*\*\*(?=\S)(?P<both>.+?)(?<=\S)\*\*\*"
    r"|\*\*(?=\S)(?P<bold>.+?)(?<=\S)\*\*"
    r"|(?<!\w)__(?=\S)(?P<bold2>.+?)(?<=\S)__(?!\w)"
    r"|\*(?=[^\s*])(?P<italic>(?:[^*]|\*\*)+?)(?<=[^\s*])\*(?!\*)"
    # Not inside a word: gui_update_beta is a name, not emphasis
    r"|(?<!\w)_(?=[^\s_])(?P<italic2>[^_]+?)(?<=\S)_(?!\w)"
    r"|~~(?=\S)(?P<strike>.+?)(?<=\S)~~"
)
_STYLES = {
    "both": {"bold": True, "italic": True},
    "bold": {"bold": True},
    "bold2": {"bold": True},
    "italic": {"italic": True},
    "italic2": {"italic": True},
    "strike": {"strike": True},
}
# GitHub shows a link to a pull request, a comparison or a commit by its short name
_GITHUB = re.compile(
    r"^https?://github\.com/[\w.\-]+/[\w.\-]+/"
    r"(?:(?:pull|issues|discussions)/(?P<number>\d+)|compare/(?P<range>[^\s?#]+)|commit/(?P<commit>[0-9a-f]{7,40}))/?$"
)
_WEB = re.compile(r"^https?://", re.IGNORECASE)


def _link_text(url: str) -> str:
    match = _GITHUB.match(url)
    if match is None:
        return url
    if match["number"]:
        return "#" + match["number"]
    if match["commit"]:
        return match["commit"][:7]
    return match["range"]


def _bare_url(url: str) -> str:
    # Without the punctuation of the sentence around it
    while url and (url[-1] in ".,;:!?'\"*_~" or (url[-1] == ")" and url.count(")") > url.count("("))):
        url = url[:-1]
    return url


def inline(text: str, style: Span = Span("")) -> list[Span]:
    spans: list[Span] = []
    position = 0

    def plain(piece: str) -> None:
        if piece:
            spans.append(replace(style, text=html.unescape(piece)))

    for match in _INLINE.finditer(text):
        plain(text[position : match.start()])
        position = match.end()
        kind = match.lastgroup
        if kind == "escaped":
            spans.append(replace(style, text=match["escaped"]))
        elif kind == "code":
            code = match["code"]
            if len(code) > 2 and code[0] == code[-1] == " ":
                code = code[1:-1]
            spans.append(replace(style, text=code, code=True))
        elif kind == "image":
            if match["alt"]:
                href = match["image"] if _WEB.match(match["image"]) else ""
                spans.append(replace(style, text=html.unescape(match["alt"]), href=style.href or href))
        elif kind == "href":
            href = match["href"] if _WEB.match(match["href"]) else ""
            spans.extend(inline(match["label"], replace(style, href=style.href or href)))
        elif kind == "auto":
            spans.append(replace(style, text=_link_text(match["auto"]), href=style.href or match["auto"]))
        elif kind == "url":
            url = _bare_url(match["url"])
            position = match.start() + len(url)
            if url:
                spans.append(replace(style, text=_link_text(url), href=style.href or url))
        elif kind == "br":
            spans.append(replace(style, text="\n"))
        elif kind == "user":
            spans.append(replace(style, text=match[0], href=style.href or "https://github.com/" + match["user"]))
        elif kind in _STYLES:
            spans.extend(inline(match[kind], replace(style, **_STYLES[kind])))
        # Any other HTML tag is left out; what it encloses stays
    plain(text[position:])
    return spans


def _visible(spans) -> bool:
    return any(span.text.strip() for span in spans)


def parse(markdown: str) -> list[Block]:
    # One block per line: GitHub keeps the line breaks of a release's notes
    text = _COMMENT.sub("", markdown.replace("\r\n", "\n").replace("\r", "\n")).expandtabs(4)
    blocks: list[Block] = []
    indents: list[int] = []  # of each open list level
    fence, code = "", []
    table_row = False  # the block before this line is a table's row

    def add(block: Block) -> None:
        if block.kind == "gap" and (not blocks or blocks[-1].kind == "gap"):
            return
        blocks.append(block)

    for line in text.split("\n"):
        stripped = line.strip()
        if fence:
            if stripped.startswith(fence) and not stripped.strip(fence[0]):
                add(Block("code", (Span("\n".join(code)),)))
                fence, code = "", []
            else:
                code.append(line)
            continue
        was_table_row, table_row = table_row, False
        if not stripped:
            add(GAP)
            continue
        match = _FENCE.match(line)
        if match:
            fence, indents = match[1], []
            continue
        match = _HEADING.match(line)
        if match:
            spans = tuple(inline(match[2], Span("", bold=True)))
            if _visible(spans):
                add(Block("heading", spans, level=len(match[1])))
            indents = []
            continue
        if _RULE.match(line):
            add(RULE)
            indents = []
            continue
        match = _ITEM.match(line)
        if match:
            indent, marker, content = len(match[1]), match[2], match[3]
            while indents and indent < indents[-1]:
                indents.pop()
            if not indents or indent > indents[-1]:
                indents.append(indent)
            task = _TASK.match(content)
            if task:
                marker, content = ("☐" if task[1] == " " else "☑"), content[task.end() :]
            elif not marker[0].isdigit():
                marker = "•"
            add(Block("item", tuple(inline(content)), level=len(indents) - 1, marker=marker))
            continue
        indent = len(line) - len(line.lstrip(" "))
        if indents and indent >= 2:
            # A further line of the item above
            spans = tuple(inline(stripped))
            if _visible(spans):
                add(Block("item", spans, level=max(0, sum(1 for known in indents if known < indent) - 1)))
            continue
        indents = []
        match = _QUOTE.match(line)
        if match:
            alert = _ALERT.match(match[1])
            spans = (Span(alert[1].capitalize(), bold=True),) if alert else tuple(inline(match[1]))
            if _visible(spans):
                add(Block("quote", spans))
            continue
        if stripped.startswith("|"):
            if _TABLE_RULE.match(line):
                if was_table_row:  # the row above was the header
                    blocks[-1] = replace(blocks[-1], spans=tuple(replace(span, bold=True) for span in blocks[-1].spans))
                continue
            cells = [cell.strip() for cell in stripped.strip("|").split("|")]
            add(Block("text", tuple(inline("   ".join(cells)))))
            table_row = True
            continue
        spans = tuple(inline(stripped))
        if _visible(spans):
            add(Block("text", spans))
    if fence and code:
        add(Block("code", (Span("\n".join(code)),)))
    while blocks and blocks[-1].kind == "gap":
        blocks.pop()
    return blocks


def shorten(markdown: str, limit: int) -> str:
    # At most limit characters, ending at the end of a line
    if len(markdown) <= limit:
        return markdown
    cut = markdown.rfind("\n", 0, limit)
    return markdown[: cut if cut > 0 else limit].rstrip() + "\n\n…"


# ------------------------------------------------------------------ the widget

HEADING_SCALE = {1: 1.4, 2: 1.2, 3: 1.08}
# A blank line between blocks, as a share of a text line
GAP_SCALE = 0.45


def text_style() -> dict:
    # Options for the tk.Text that render() fills
    return {
        "background": color("text_bg"),
        "foreground": color("text_fg"),
        "selectbackground": color("text_select"),
        "inactiveselectbackground": color("text_select"),
        "insertwidth": 0,
        "relief": "flat",
        "borderwidth": 0,
        "highlightthickness": 0,
        "wrap": "word",
        "padx": 14,
        "pady": 10,
        "spacing2": 2,
        "cursor": "arrow",
    }


class _Fonts:
    # The app's text font in each weight and size the notes need. Tk drops a font once its object goes
    def __init__(self, widget):
        self.widget = widget
        base = None
        for name in ("SunValleyBodyFont", "TkDefaultFont"):
            try:
                base = tkfont.nametofont(name, root=widget)
                break
            except tk.TclError:
                continue
        actual = base.actual() if base is not None else {"family": "TkDefaultFont", "size": 10}
        self.family = actual["family"]
        # As configured: negative sizes are pixels, and scaling keeps the sign
        self.size = int(base.cget("size") if base is not None else 0) or int(actual["size"])
        self._mono = ""
        self._made: dict = {}

    def mono_family(self) -> str:
        if not self._mono:
            families = set(tkfont.families(self.widget))
            wanted = ("Consolas", "Cascadia Mono", "DejaVu Sans Mono", "Menlo")
            self._mono = next((name for name in wanted if name in families), "")
            self._mono = self._mono or tkfont.nametofont("TkFixedFont", root=self.widget).actual("family")
        return self._mono

    def get(self, scale: float = 1.0, bold: bool = False, italic: bool = False, mono: bool = False) -> tkfont.Font:
        key = (scale, bold, italic, mono)
        if key not in self._made:
            size = self.size * scale
            self._made[key] = tkfont.Font(
                root=self.widget,
                family=self.mono_family() if mono else self.family,
                size=min(-1, round(size)) if size < 0 else max(1, round(size)),
                weight="bold" if bold else "normal",
                slant="italic" if italic else "roman",
            )
        return self._made[key]


def render(widget: tk.Text, markdown: str, open_link=webbrowser.open) -> None:
    # Replace the widget's content with the formatted text, and leave it read-only
    blocks = parse(markdown)
    fonts = _Fonts(widget)
    widget._markdown_fonts = fonts  # kept for as long as the widget shows them
    widget.configure(state="normal", font=fonts.get())
    widget.delete("1.0", "end")
    for tag in widget.tag_names():
        if tag != "sel":
            widget.tag_delete(tag)

    body = fonts.get()
    em = body.measure("0")
    # Each list level starts under the text of a bullet one level up; numbers get the room their widest one needs
    bullet = body.measure("•") + em
    numbers: dict[int, int] = {}
    for block in blocks:
        if block.kind == "item" and block.marker[:1].isdigit():
            numbers[block.level] = max(numbers.get(block.level, bullet), body.measure(block.marker) + em // 2)

    widget.tag_configure("text", spacing3=3)
    widget.tag_configure("gap", font=fonts.get(GAP_SCALE))
    widget.tag_configure("rule", font=fonts.get(0.12), background=color("border"))
    widget.tag_configure("quote", lmargin1=em * 2, lmargin2=em * 2, foreground=color("muted"), spacing3=3)
    widget.tag_configure("block_code", lmargin1=em, lmargin2=em, background=color("surface"), wrap="none")
    widget.tag_configure("code", background=color("surface"))
    widget.tag_configure("strike", overstrike=True)
    widget.tag_configure("link", foreground=color("accent"), underline=True)
    for level in range(1, 7):
        above = round(em * HEADING_SCALE.get(level, 1.0))
        widget.tag_configure(f"heading{level}", foreground=color("heading"), spacing1=above, spacing3=4)

    def font_tag(scale=1.0, bold=False, italic=False, mono=False) -> str:
        tag = f"font_{scale}_{int(bold)}{int(italic)}{int(mono)}"
        if tag not in font_tags:
            font_tags.add(tag)
            widget.tag_configure(tag, font=fonts.get(scale, bold, italic, mono))
        return tag

    def put(spans, block_tag: str, scale: float = 1.0) -> None:
        for span in spans:
            tags = [block_tag, font_tag(scale, span.bold, span.italic, span.code)]
            if span.code:
                tags.append("code")
            if span.strike:
                tags.append("strike")
            if span.href:
                tags += ["link", f"link_{len(links)}"]
                links[tags[-1]] = span.href
            widget.insert("end", span.text, tuple(tags))
        widget.insert("end", "\n", (block_tag,))

    font_tags: set[str] = set()
    links: dict[str, str] = {}  # tag: address
    widget._markdown_links = links
    first = True
    for index, block in enumerate(blocks):
        following = blocks[index + 1].kind if index + 1 < len(blocks) else ""
        if block.kind == "gap":
            # Headings bring their own space, and a list's items stay together
            before = blocks[index - 1].kind if index else ""
            if following != "heading" and not (before == following == "item"):
                widget.insert("end", "\n", ("gap",))
        elif block.kind == "rule":
            widget.insert("end", "\n", ("gap",))
            widget.insert("end", "\n", ("rule",))
            widget.insert("end", "\n", ("gap",))
        elif block.kind == "heading":
            tag = f"heading{block.level}"
            if first:  # no space above the notes' first line
                widget.tag_configure(tag + "_first", foreground=color("heading"), spacing3=4)
                tag += "_first"
            put(block.spans, tag, HEADING_SCALE.get(block.level, 1.0))
        elif block.kind == "item":
            numbered = block.marker[:1].isdigit()
            tag = f"item{block.level}_{int(bool(block.marker))}{int(numbered)}"
            start = 2 + bullet * block.level
            text_at = start + (numbers[block.level] if numbered else bullet)
            widget.tag_configure(
                tag, lmargin1=start if block.marker else text_at, lmargin2=text_at, tabs=(text_at,), spacing3=3
            )
            if block.marker:
                widget.insert("end", block.marker + "\t", (tag, font_tag()))
            put(block.spans, tag)
        elif block.kind == "code":
            widget.insert("end", block.spans[0].text + "\n", ("block_code", font_tag(mono=True)))
        else:
            put(block.spans, block.kind)
        first = False
    if widget.get("end-2c", "end-1c") == "\n":
        widget.delete("end-2c", "end-1c")

    def hover(inside: bool) -> None:
        widget.configure(cursor="hand2" if inside else "arrow")

    def click(event) -> None:
        url = link_at(widget, f"@{event.x},{event.y}")
        if url:
            open_link(url)

    widget.tag_bind("link", "<ButtonRelease-1>", click)
    widget.tag_bind("link", "<Enter>", lambda _e: hover(True))
    widget.tag_bind("link", "<Leave>", lambda _e: hover(False))
    widget.tag_raise("link")
    widget.tag_raise("sel")
    widget.configure(state="disabled")


def link_at(widget: tk.Text, index: str) -> str:
    # The address the text at index links to, or ""
    links = getattr(widget, "_markdown_links", {})
    return next((links[tag] for tag in widget.tag_names(index) if tag in links), "")


def rows_needed(widget: tk.Text) -> int:
    # Height, in the widget's lines, that shows all of its text at its current width
    pixels = int(widget.tk.call(widget._w, "count", "-update", "-ypixels", "1.0", "end"))
    line = tkfont.Font(root=widget, font=widget.cget("font")).metrics("linespace")
    return max(1, math.ceil(pixels / max(1, line)))
