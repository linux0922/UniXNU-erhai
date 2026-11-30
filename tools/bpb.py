#!/usr/bin/env python3
"""Show the FAT volume parameters of an Erhai image (sanity check before writing)."""
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from fatimg import unpack, Fat

for arg in sys.argv[1:]:
    prefix, fat, dtb = unpack(Path(arg).read_bytes())
    vol = Fat(fat)
    used = sum(1 for c in range(2, 200000) if vol.next_cluster(c) != 0) if False else None
    print(f"== {arg}")
    print(f"   bps={vol.bps} spc={vol.spc} cluster={vol.cluster_bytes} reserved={vol.reserved} fats={vol.nfats} "
          f"fatsz={vol.fatsz} total={vol.total} root_entries={vol.root_entries} root_cluster={vol.root_cluster}")
    print(f"   fat32={vol.fat32} data_offset={vol.data_offset} clusters={(len(fat) - vol.data_offset) // vol.cluster_bytes}")
    free = 0
    last = (len(fat) - vol.data_offset) // vol.cluster_bytes + 1
    for c in range(2, last):
        v, = struct.unpack_from("<I", fat, vol.fat_offset + c * 4)
        if (v & 0x0FFFFFFF) == 0:
            free += 1
    print(f"   free clusters={free} free MiB={free * vol.cluster_bytes / 1048576:.1f}")
