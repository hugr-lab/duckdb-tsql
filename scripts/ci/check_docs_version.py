#!/usr/bin/env python3
"""Fail if the pages that name the version of tsql name another one than description.yml.

A tag freezes website/docs as the documentation of that version, so the pages have to be right before it. A release
candidate is not a version of the documentation and is not checked.
"""
import re
import sys

PAGES = ("website/docs/getting-started.md", "website/docs/index.md")


def main():
    with open("description.yml", encoding="utf-8") as file:
        found = re.search(r'^  version: "(.+)"$', file.read(), re.M)
    if not found:
        print("description.yml has no version")
        return 1
    version = found.group(1)
    if "-" in version:
        print(f"{version} is a release candidate: the pages are not checked")
        return 0
    bad = 0
    for page in PAGES:
        with open(page, encoding="utf-8") as file:
            text = file.read()
        named = set(re.findall(r"\b(?:tsql-|This version, |\d+\.\d+\.\d+ for )(\d+\.\d+\.\d+)\b", text))
        if named != {version}:
            print(f"{page} names {', '.join(sorted(named)) or 'no version'}, description.yml says {version}")
            bad = 1
    if not bad:
        print(f"the pages name {version}")
    return bad


if __name__ == "__main__":
    sys.exit(main())
