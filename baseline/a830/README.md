# What the A830 build needs that the prepared tree does not carry

`tools/build a830` used to read all of this from `~/erhai-a830-s0`, a directory that existed only on the
maintainer's machine and was never described anywhere. That made the first build fail at
`AdrenoPM4.h: file not found`, then at `ArmSmmu4KLiveArena`, then at a missing `NativeAdrenoAccelerator.o`.
Each of those was one of these files.

| path | what it is | licence |
| --- | --- | --- |
| `kits/Sm8750Platform/` | the GMU, SMMU takeover, RPMh and GCC bindings the driver links against, derived from UniXNU-sm8550-common | BSD-2-Clause-Patent |
| `inputs/PaganiGpuInputs.h` | GPU resource digests generated from the device's runtime DTB | generated, no vendor code |
| `inputs/PaganiGpuFirmwarePins.h` | firmware pin table for the same build | generated |
| `inputs/input-report.json` | how those digests were produced, kept so they can be re-derived | generated |
| `components.toml` | the board's UniXNU component list. `build-adreno830.py` reads it only as "this is a UniXNU tree"; the file is here because a prepared tree has none | project |

## What is deliberately not here

`ErhaiGpuFirmware.S` stays out: it is 20 lines of assembly whose only content is
`.incbin "…/gen80000_gmu.bin"`, the Qualcomm GMU firmware blob from a Linux `linux-firmware` package. That
blob is not redistributable and not part of this repository, so the assembly alone would be useless and the
blob cannot be shipped. A builder who has `gen80000_gmu.bin` can write the `.S` into
`inputs/` and the probe will compile it; otherwise the probe copies
`baseline/prebuilt/ErhaiGpuFirmware.o`, whose hash is recorded there.

## The one that is still a snapshot

`ArmSmmu4K` is not here because it is a third-party repository. `baseline/PIN-SMMU` pins the commit these
sources were written against, and `tools/build inputs` fetches it into `work/inputs/smmu4k/ArmSmmu4K`.
Later commits change `ArmSmmu4KLiveArena`, and `NativeAdrenoSmmuMemory.cpp` then fails to
aggregate-initialise it — which is the whole reason the version is pinned rather than taken from whatever
`../UniXNU` happens to have checked out.
