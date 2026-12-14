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
OPTIONS = "-std=c++23 -O3"
LIBS = [{"name": "mp-coro", "ver": "feature-coroutine-context"}]
EXTRA_LIBS = {"7-stdexec": [{"name": "stdexec", "ver": "trunk"}]}
FONT = {"fontScale": 16, "fontUsePx": True}
FILTERS = {
    "binaryObject": False, "binary": False, "execute": False, "intel": True, "demangle": True,
    "verboseDemangling": True, "labels": True, "libraryCode": False, "directives": True, "commentOnly": True,
    "trim": False, "debugCalls": False,
}


def component(name: str, title: str, state: dict) -> dict:
    return {"type": "component", "componentName": name, "componentState": state, "title": title,
            "isClosable": True, "reorderEnabled": True}


def stack(item: dict, **size) -> dict:
    return {"type": "stack", "content": [item], "activeItemIndex": 0, "isClosable": True, "reorderEnabled": True,
            **size}


def state(path: pathlib.Path) -> dict:
    """The layout: the source on the left; on the right the assembly, and below it the program's output or, for an
    example that must not compile, the compiler's diagnostics."""
    libs = LIBS + EXTRA_LIBS.get(path.stem, [])
    editor = component("codeEditor", "C++ source #1",
                       {"id": 1, "source": path.read_text(), "lang": "c++", "filename": False, **FONT})
    compiler = component("compiler", "Compiler", {
        "id": 1, "compiler": COMPILER, "source": 1, "options": OPTIONS, "filters": FILTERS, "libs": libs,
        "lang": "c++", "flagsViewOpen": False, "overrides": [], **FONT})
    if "-error-" in path.name:
        below = component("output", "Compiler output", {"compiler": 1, "editor": 1, "wrap": True, **FONT})
    else:
        below = component("executor", "Executor", {
            "id": 1, "compilerName": "", "compiler": COMPILER, "source": 1, "options": OPTIONS, "execArgs": "",
            "execStdin": "", "libs": libs, "lang": "c++", "compilationPanelShown": False, "compilerOutShown": False,
            "argsPanelShown": False, "stdinPanelShown": False, "wrap": False, "overrides": [], "runtimeTools": [],
            "fontScale": 18, "fontUsePx": True})
    right = {"type": "column", "width": 50, "isClosable": True, "reorderEnabled": True,
             "content": [stack(compiler, height=64), stack(below, height=36)]}
    row = {"type": "row", "isClosable": True, "reorderEnabled": True,
           "content": [stack(editor, width=50), right]}
    return {"config": {"content": [row]}}


def short_link(s: dict) -> str:
    request = urllib.request.Request(
        "https://godbolt.org/api/shortener",
        data=json.dumps(s).encode(),
        headers={"Content-Type": "application/json", "Accept": "application/json"},
    )
    with urllib.request.urlopen(request, timeout=60) as response:
        return json.load(response)["url"]


def local_link(s: dict) -> str:
    # `clientstate` takes sessions, not a layout: Compiler Explorer arranges the panes itself
    layout = s["config"]["content"][0]["content"]
    editor = layout[0]["content"][0]["componentState"]
    compiler = layout[1]["content"][0]["content"][0]["componentState"]
    compiler = {"id": compiler["compiler"], "options": compiler["options"], "libs": compiler["libs"]}
    session = {"id": 1, "language": "c++", "source": editor["source"], "compilers": [compiler]}
    if layout[1]["content"][1]["content"][0]["componentName"] == "executor":
        session["executors"] = [{"compiler": compiler}]
    s = {"sessions": [session]}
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
