"""Select verbatim controller definitions for bounded executable fixtures."""

import re


def functions(source, names, *, allow_external=False):
    bodies = []
    for name in names:
        prefix = r"(?:static )?" if allow_external else "static "
        start = re.search(rf"^{prefix}[^\n]*\b{name}\(", source, re.MULTILINE)
        if not start:
            raise AssertionError(f"Missing controller function: {name}")
        end = source.index("\n}", start.start()) + 2
        bodies.append(source[start.start() : end])
    return "\n\n".join(bodies) + "\n"


def structures(source, names):
    bodies = []
    for name in names:
        start = source.index(f"struct {name} {{")
        end = source.index("\n};", start) + 3
        bodies.append(source[start:end])
    return "\n\n".join(bodies) + "\n"
