#!/usr/bin/env python3
"""Build the bundled domain index from HaGeZi's *-onlydomains.txt lists."""

import argparse
import re
import struct
from pathlib import Path


DOMAIN = re.compile(r"[a-z0-9-]+(?:\.[a-z0-9-]+)+")


def domain_hash(domain):
    value = 14695981039346656037
    for byte in domain.encode("ascii"):
        value = ((value ^ byte) * 1099511628211) & ((1 << 64) - 1)
    return value


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("lists", nargs="+", type=Path)
    args = parser.parse_args()
    domains = set()
    for path in args.lists:
        for line in path.read_text(encoding="utf-8").splitlines():
            domain = line.strip().lower().rstrip(".")
            if not domain or domain.startswith("#"):
                continue
            if not DOMAIN.fullmatch(domain):
                parser.error(f"Unexpected domain format in {path.name}")
            domains.add(domain)

    hashes = sorted({domain_hash(domain) for domain in domains})
    if not hashes:
        parser.error("The domain lists are empty")
    args.output.write_bytes(struct.pack(f"<{len(hashes)}Q", *hashes))
    print(f"Indexed {len(domains)} unique domains")


if __name__ == "__main__":
    main()
