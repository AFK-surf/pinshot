"""Encode a stable release version as the macOS and update-feed build number."""

import re
import sys


def release_build(version):
    match = re.fullmatch(r"(0|[1-9][0-9]{0,4})\.(0|[1-9][0-9]{0,4})\.(0|[1-9][0-9]{0,4})", version)
    if not match:
        raise ValueError("Expected MAJOR.MINOR.PATCH with at most five digits per field")
    major, minor, patch = map(int, match.groups())
    build = major * 10**10 + minor * 10**5 + patch
    if build == 0:
        raise ValueError("Release build must be positive")
    return build


if __name__ == "__main__":
    try:
        print(release_build(sys.argv[1]))
    except ValueError as error:
        raise SystemExit(str(error))
