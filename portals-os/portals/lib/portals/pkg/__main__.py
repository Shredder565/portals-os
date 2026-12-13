"""python3 -m portals.pkg ... (the same as `portals pkg ...`)."""
import sys

from .cli import main

sys.exit(main())
