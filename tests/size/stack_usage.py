#!/usr/bin/env python3
"""Worst-case stack of the core's entry points, from gcc's call graph.

    stack_usage.py CALLGRAPH.ci ENTRY [ENTRY ...]

CALLGRAPH.ci is what gcc writes for one object with `-fcallgraph-info=su`: a
node per function with its frame size from `-fstack-usage`, and an edge per
call. For each ENTRY the script prints the deepest call path through the
object and its total, the sum of the frames on the path:

    tmd_apply 1256 B: tmd_apply 0 > tmd_apply_source.isra 1256

Not counted, because the object does not hold them: indirect calls (the
port's functions and the patch source's read()), functions defined elsewhere
(tmd_ports(), tmd_layout()) and libc builtins (memcpy, memset). A frame a
tail call replaces is still counted, so the total is an upper bound.

Exits 1 when an entry is missing, when a function on a path has a frame that
is not static (alloca or a variable-length array) or a frame size the script
cannot read, or when functions call each other in a cycle, since then no
bound exists.

License: Apache-2.0
"""

import re
import sys

NODE = re.compile(r'^node: \{ title: "([^"]*)" label: "([^"]*)"')
EDGE = re.compile(r'^edge: \{ sourcename: "([^"]*)" targetname: "([^"]*)"')
FRAME = re.compile(r"\\n(\d+) bytes \(([a-z,]+)\)$")


class StackError(Exception):
    pass


def parse(text):
    """Return ({title: (name, bytes, qualifier) or None}, {title: [callee]}).

    A node gcc draws as an ellipse (an external function, a builtin or the
    indirect-call placeholder) has no frame and maps to None. A function
    defined in the object always has one: if its label has none this script
    can read, it maps to (name, None, None), an error on any path through it.
    """
    nodes = {}
    calls = {}
    for line in text.splitlines():
        m = NODE.match(line)
        if m:
            title, label = m.groups()
            frame = FRAME.search(label)
            name = label.split("\\n", 1)[0]
            if frame:
                nodes[title] = (name, int(frame.group(1)), frame.group(2))
            elif "shape : ellipse" in line:
                nodes[title] = None
            else:
                nodes[title] = (name, None, None)
            continue
        m = EDGE.match(line)
        if m:
            source, target = m.groups()
            calls.setdefault(source, [])
            if target not in calls[source]:
                calls[source].append(target)
    return nodes, calls


def deepest(nodes, calls, entry):
    """Return (total bytes, [(name, bytes), ...]) of the deepest path from entry."""
    memo = {}

    def walk(title, active):
        info = nodes.get(title)
        if info is None:
            return 0, []
        if title in active:
            raise StackError(f"recursion through {info[0]}: no bound")
        if title in memo:
            return memo[title]
        name, size, qualifier = info
        if size is None:
            raise StackError(f"no frame size for {name} in its label: no bound")
        if qualifier != "static":
            raise StackError(f"{name} has a {qualifier} frame: no bound")
        best = (0, [])
        for callee in calls.get(title, []):
            sub = walk(callee, active | {title})
            if sub[0] > best[0]:
                best = sub
        memo[title] = (size + best[0], [(name, size)] + best[1])
        return memo[title]

    titles = [t for t, info in nodes.items() if info is not None and info[0] == entry]
    if len(titles) != 1:
        raise StackError(f"entry point {entry} not found once in the call graph")
    return walk(titles[0], frozenset())


def main(argv):
    if len(argv) < 3:
        print(__doc__.split("\n\n")[1], file=sys.stderr)
        return 2
    with open(argv[1], encoding="utf-8") as f:
        nodes, calls = parse(f.read())
    try:
        for entry in argv[2:]:
            total, path = deepest(nodes, calls, entry)
            steps = " > ".join(f"{name} {size}" for name, size in path)
            print(f"{entry} {total} B: {steps}")
    except StackError as e:
        print(f"stack_usage: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
