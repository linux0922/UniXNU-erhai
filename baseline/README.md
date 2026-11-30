# baseline overlay

The device tree that the developer lane actually compiles is a working tree of
`xuqian-git/UniXNU-erhai` (pinned in `PIN`) with local changes that were never committed anywhere:

- `drivers/NativeUfs/` — the local-UFS storage driver used for the on-disk system volume
- `drivers/BootProgress/BootProcessProbe.c`, `kits/erhai/LegacyDisplayProbe.cpp`, `scripts/make-erhai-adt.py` — modified
- `scripts/link-usb-source-kernel.py` — 13,955 B version (the pinned baseline ships 4,843 B without the local-root path)
- smaller updates to the board scripts, `configs/erhai_defconfig` and `patches/unixnu-source-kernel.patch`

`scripts/fetch-inputs.py` reconstructs it at `work/baseline` by extracting `PIN` and copying this overlay over it.
Files here win over the pinned checkout; nothing here is generated.

`PIN-PAGANI` pins `Shad0w23333/UniXNU-Pagani_SM8750` for `pagani-a830-reference`, which supplies the A830 compile
reference the driver build expects.
