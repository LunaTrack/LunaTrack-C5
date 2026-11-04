#!/usr/bin/env python3
"""Packs the setup page for embedding: inlines its stylesheet and scripts into
one file, then gzip -9 with a fixed mtime and no file name, so that the same
page always gives the same bytes."""

import gzip
import pathlib
import re
import sys


def inline(page: pathlib.Path) -> bytes:
    root = page.parent

    def read(relative: str) -> str:
        return (root / relative).read_text(encoding="utf-8")

    def style(match: re.Match) -> str:
        return "<style>\n" + read(match.group(1)) + "</style>"

    def script(match: re.Match) -> str:
        source = read(match.group(1))

        # It would end the inline element early.
        if "</script" in source:
            raise ValueError(f"{match.group(1)} contains </script")

        return "<script>\n" + source + "</script>"

    text = page.read_text(encoding="utf-8")
    text = re.sub(r'<link rel="stylesheet" href="([^"]+)">', style, text)
    text = re.sub(r'<script src="([^"]+)"></script>', script, text)

    return text.encode("utf-8")


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: pack_page.py <index.html> <output>", file=sys.stderr)
        return 2

    data = inline(pathlib.Path(sys.argv[1]))

    with open(sys.argv[2], "wb") as target:
        with gzip.GzipFile(filename="", mode="wb", fileobj=target, compresslevel=9, mtime=0) as packed:
            packed.write(data)

    return 0


if __name__ == "__main__":
    sys.exit(main())
