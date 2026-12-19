# SPDX-License-Identifier: GPL-3.0-or-later
"""Export pre-log N3 head-tracking frames as JSON Lines."""

import argparse
from dataclasses import asdict
import json
from pathlib import Path
import sys
from typing import BinaryIO

from openn3display.headtracking import iter_samples


def emit(source: BinaryIO) -> None:
    for sample in iter_samples(source):
        print(json.dumps(asdict(sample)), flush=True)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", nargs="?", default="-", help="binary capture or - for stdin")
    args = parser.parse_args()
    try:
        if args.input == "-":
            emit(sys.stdin.buffer)
        else:
            with Path(args.input).open("rb") as source:
                emit(source)
    except (OSError, ValueError) as exc:
        parser.exit(1, f"{parser.prog}: {exc}\n")


if __name__ == "__main__":
    main()
