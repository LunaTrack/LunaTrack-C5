#!/usr/bin/env python3
"""Compresses the setup page for embedding: gzip -9 with a fixed mtime and no
file name, so that the same page always gives the same bytes."""

import gzip
import sys


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: gzip_page.py <input> <output>", file=sys.stderr)
        return 2

    with open(sys.argv[1], "rb") as source:
        data = source.read()

    with open(sys.argv[2], "wb") as target:
        with gzip.GzipFile(filename="", mode="wb", fileobj=target, compresslevel=9, mtime=0) as packed:
            packed.write(data)

    return 0


if __name__ == "__main__":
    sys.exit(main())
