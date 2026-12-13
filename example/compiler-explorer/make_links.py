#!/usr/bin/env python3
# The MIT License (MIT)
#
# Copyright (c) 2026 Mateusz Pusz
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in all
# copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
# SOFTWARE.

"""Makes the Compiler Explorer links of docs/coroutine-context/ from the sources in this directory.

A link embeds its source, so it must be made again whenever an example changes:

    example/compiler-explorer/make_links.py            # upload, then update the link definitions in the documents
    example/compiler-explorer/make_links.py --local    # print long `clientstate` links instead, nothing is uploaded

Each document refers to an example as `[...][ce-<name>]` and defines `[ce-<name>]: <url>` at its end.
"""

import base64
import json
import pathlib
import re
import sys
import urllib.request

HERE = pathlib.Path(__file__).resolve().parent
DOCS = HERE.parent.parent / "docs" / "coroutine-context"

COMPILER = "clang_coroutine_context"  # the Clang prototype on Compiler Explorer
OPTIONS = "-std=c++23 -O2"
LIBS = [{"name": "mp-coro", "ver": "feature-coroutine-context"}]
EXTRA_LIBS = {"7-stdexec": [{"name": "stdexec", "ver": "trunk"}]}


def state(path: pathlib.Path) -> dict:
    compiler = {"id": COMPILER, "options": OPTIONS, "libs": LIBS + EXTRA_LIBS.get(path.stem, [])}
    session = {"id": 1, "language": "c++", "source": path.read_text(), "compilers": [compiler]}
    if "-error-" not in path.name:  # an example that compiles also runs
        session["executors"] = [{"compiler": compiler}]
    return {"sessions": [session]}


def short_link(s: dict) -> str:
    request = urllib.request.Request(
        "https://godbolt.org/api/shortener",
        data=json.dumps(s).encode(),
        headers={"Content-Type": "application/json", "Accept": "application/json"},
    )
    with urllib.request.urlopen(request, timeout=60) as response:
        return json.load(response)["url"]


def local_link(s: dict) -> str:
    encoded = base64.urlsafe_b64encode(json.dumps(s, separators=(",", ":")).encode()).decode()
    return f"https://godbolt.org/clientstate/{encoded}"


def main() -> None:
    local = "--local" in sys.argv[1:]
    links = {}
    for path in sorted(HERE.glob("*.cpp")):
        links[path.stem] = (local_link if local else short_link)(state(path))
        print(f"[ce-{path.stem}]: {links[path.stem]}")
    if local:
        return
    for doc in sorted(DOCS.glob("*.md")):
        text = doc.read_text()
        updated = re.sub(
            r"^\[ce-([0-9a-z-]+)\]: \S+$",
            lambda m: f"[ce-{m[1]}]: {links[m[1]]}" if m[1] in links else m[0],
            text,
            flags=re.MULTILINE,
        )
        if updated != text:
            doc.write_text(updated)
            print(f"updated {doc.relative_to(HERE.parent.parent)}")


if __name__ == "__main__":
    main()
