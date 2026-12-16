"""Allow the editor's Run button to check the exercise currently open."""

import sys
from pathlib import Path


def check(number):
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
    from coach import main

    raise SystemExit(main([str(number), *sys.argv[1:]]))
