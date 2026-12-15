"""Version comparison for the v() function in gyp condition expressions.

Versions compare by their leading dotted integers, so "1.0" equals "1.0.0" and
"2.10" is newer than "2.9". Anything after them, such as "rc1" or "-ubuntu", is
ignored, so build tools with unusual version strings still compare by release.
"""

import functools
import re

_VERSION_RE = re.compile(r"v?(\d+(?:\.\d+)*)", re.IGNORECASE)


@functools.total_ordering
class Version:
    """A version such as "2.26" or "11.0.0"."""

    def __init__(self, version):
        match = _VERSION_RE.match(version.strip())
        if not match:
            raise ValueError(f"Invalid version: {version!r}")
        release = [int(part) for part in match[1].split(".")]
        while len(release) > 1 and release[-1] == 0:
            release.pop()
        self._key = tuple(release)
        self._version = version

    def __repr__(self):
        return f"<Version({self._version!r})>"

    def __hash__(self):
        return hash(self._key)

    def __eq__(self, other):
        if not isinstance(other, Version):
            return NotImplemented
        return self._key == other._key

    def __lt__(self, other):
        if not isinstance(other, Version):
            return NotImplemented
        return self._key < other._key
