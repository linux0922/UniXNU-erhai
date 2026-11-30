#!/usr/bin/env python3
"""List kernel symbols matching a substring."""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from fatimg import image_kernel
from macho import MachO

kernel = image_kernel(Path(sys.argv[1]).read_bytes())
m = MachO(kernel)
needle = sys.argv[2].lower()
for name, address in sorted(m.symbols.items(), key=lambda item: item[1]):
    if needle in name.lower():
        print(f"{address:#014x}  {name}")
