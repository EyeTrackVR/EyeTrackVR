# Writes src/contrib/unicode_tables.inc from Python's unicodedata, so that clean_hmd() and redact() class characters as the
# Python release and the maintainers' tools do: python app/tests/golden/contrib_unicode_tables.py

from pathlib import Path
import unicodedata

ALL = range(0x110000)
HANGUL = range(0xAC00, 0xD7A4)  # composed by rule


def ranges(test):
    found = []
    for code in ALL:
        if test(chr(code)):
            if found and found[-1][1] == code - 1:
                found[-1][1] = code
            else:
                found.append([code, code])
    return found


def combining():
    found = []
    for code in ALL:
        if order := unicodedata.combining(chr(code)):
            if found and found[-1][1] == code - 1 and found[-1][2] == order:
                found[-1][1] = code
            else:
                found.append([code, code, order])
    return found


def decompositions():
    found = []
    for code in ALL:
        text = unicodedata.decomposition(chr(code))
        if not text or text.startswith("<") or code in HANGUL:
            continue
        parts = [int(part, 16) for part in text.split()]
        composes = len(parts) == 2 and unicodedata.normalize("NFC", "".join(map(chr, parts))) == chr(code)
        found.append([code, *parts, *[0] * (2 - len(parts)), int(composes)])
    return found


def table(kind, name, rows):
    lines, line = [f"constexpr {kind} {name}[] = {{"], "   "
    for row in rows:
        item = " {" + ", ".join(f"0x{value:X}" if value > 9 else str(value) for value in row) + "},"
        if len(line) + len(item) > 140:
            lines.append(line)
            line = "   "
        line += item
    return "\n".join([*lines, line, "};"])


tables = [
    f"// Unicode {unicodedata.unidata_version}. Made by tests/golden/contrib_unicode_tables.py, not edited by hand",
    table("Range", "kWord", ranges(str.isalnum)),
    table("Range", "kDecimal", ranges(str.isdecimal)),
    "// Every category but C (control, format, surrogate, private use, unassigned)",
    table("Range", "kVisible", ranges(lambda c: unicodedata.category(c)[0] != "C")),
    table("CombiningRange", "kCombining", combining()),
    "// What a character is made of, and whether NFC puts it together again",
    table("Decomposition", "kDecompositions", decompositions()),
]
target = Path(__file__).resolve().parents[2] / "src/contrib/unicode_tables.inc"
target.write_text("\n".join(tables) + "\n", encoding="utf-8", newline="\n")
