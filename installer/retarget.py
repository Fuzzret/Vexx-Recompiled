#!/usr/bin/env python3
"""Rewrite the addresses in our sources for another release of the game.

The sources are written for the North American program. A release's table in
releases/ says where the same code and data are in its default.xbe.

    python retarget.py releases/eu.json IN OUT

An address of the game that the table does not have is an error: add it to the
table rather than leave the other release with the American one.
"""
import json
import re
import sys

# Numbers in the range of the game's addresses that are not addresses in it.
NOT_ADDRESSES = {0x11000, 0x1FE000,      # start and about the end of the code
                 0x20000, 0x30003, 0x40000, 0x70000, 0x141820}
TOKEN = re.compile(r"\bsub_([0-9A-F]{8})|\b0x([0-9A-Fa-f]+)(?=u?\b)")
COMMENT = re.compile(r"/\*.*?\*/|//[^\n]*", re.S)


def load(path):
    with open(path, encoding="utf-8") as fh:
        r = json.load(fh)
    return {int(a, 16): int(b, 16) for a, b in r["addresses"].items()}


def missing(text, table, python=False):
    """The game's addresses used in the code (not the comments) of a source."""
    code = re.sub(r"#[^\n]*", "", text) if python else COMMENT.sub("", text)
    found = set()
    for m in TOKEN.finditer(code):
        va = int(m.group(1) or m.group(2), 16)
        if 0x11000 <= va < 0x260000 and va not in table and va not in NOT_ADDRESSES:
            found.add(va)
    return sorted(found)


def retarget(text, table):
    def one(m):
        va = int(m.group(1) or m.group(2), 16)
        if va not in table:
            return m.group(0)
        if m.group(1):
            return "sub_%08X" % table[va]
        return "0x%0*X" % (len(m.group(2)), table[va])
    return TOKEN.sub(one, text)


def convert(table_path, src, dst):
    table = load(table_path)
    with open(src, "rb") as fh:
        text = fh.read().decode("utf-8")
    # The seeds' notes mention other addresses; only the starts are used.
    if src.endswith(".json"):
        seeds = json.loads(text)
        left = sorted({int(s["start"], 16) for s in seeds} - set(table))
    else:
        left = missing(text, table, src.endswith(".py"))
    if left:
        sys.exit("%s: not in %s: %s" % (src, table_path, " ".join("%08X" % a for a in left)))
    with open(dst, "wb") as fh:
        fh.write(retarget(text, table).encode("utf-8"))


if __name__ == "__main__":
    convert(*sys.argv[1:4])
