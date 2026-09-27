#!/usr/bin/env python3
"""ternc: the Tern compiler. The implementation lives in compiler/ (see compiler/__init__.py)."""
import sys

from compiler.driver import main

if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
