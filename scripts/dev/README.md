# scripts/dev — developer lane

These scripts produced every image listed in `docs/STATUS.md`. They are **not hermetic**: they expect the host
layout in `docs/BUILD.md` (a prepared UniXNU tree, a base image container and the A830 archive directory).

They are kept here because they are the executable record of how the kernel is linked: which objects are
replaced, which symbols are globalised, which XNU object is substituted. When the same steps are expressed as
`board.toml` components, these scripts become redundant — that is the integration task described in
`docs/BUILD.md`.

| Script | Role |
| --- | --- |
| `build-erhai-smp8-s9.sh` | driver entry: links A830 objects, display archive, grant object, then prelinks |
| `link-erhai-local-gpu.py` | relinks `source-kernel.macho` from the base tree with the given archives |
| `build-erhai-a830-probe.py` | compiles the S9/A830 probe objects against a prepared tree |
| `build-erhai-vsync.py`, `build-presenter.py` | rebuild the display archive / GOP presenter object |
| `pack-kernel.py` | replace only `kernel.macho` inside an existing image |
| `package-erhai-metal-accelerator.py` | rebuild the GPU addon and its owner trust bundle |
| `prepare-recovery6-kernel.py` | prelink step (compressed + compat kernel) |
| `set-bootarg.py`, `globalize-symbol.py`, `dump-fat.py`, `fat-check.py` | helpers |

Every path they assume is printed at the top of each file. Nothing here writes to a device.
