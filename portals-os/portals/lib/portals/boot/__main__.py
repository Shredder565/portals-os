"""python3 -m portals.boot ...  (same as `portals boot ...`)."""
import sys

from .cli import main

sys.exit(main())
