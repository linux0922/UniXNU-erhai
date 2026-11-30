"""Verify Erhai PCIe Wi-Fi wiring and firmware against the local Linux port."""

import argparse
import hashlib
import json
import struct
from pathlib import Path

from dtb_dump import parse
from fatimg import unpack


PCIE = "/soc@0/pcie@1c00000"
FIRMWARE = "ath12k/WCN7860/hw2.0/"
RUNTIME_FILES = {"amss.bin", "m3.bin", "board-2.bin", "regdb.bin", "aux_ucode.bin", "bdwlan.elf"}
WIFI_PMU = "/wcn7860-pmu"


def cells(data):
    return tuple(value for (value,) in struct.iter_unpack(">I", data))


def power_inputs(nodes, port):
    phandles = {props["phandle"]: name for name, props in nodes.items() if "phandle" in props}
    phy = phandles[port["phys"]]
    phy_props = nodes[phy]
    if (phy_props["compatible"] != b"qcom,sm8750-qmp-gen3x2-pcie-phy\0"
            or struct.unpack(">QQ", phy_props["reg"]) != (0x01C06000, 0x2000)):
        raise ValueError("unexpected PCIe0 PHY")

    def rail(handle):
        path = phandles[handle]
        props = nodes[path]
        bus, _, name = path.rpartition("/")
        controller, _, _ = bus.rpartition("/")
        pmic = nodes[bus]["qcom,pmic-id"].rstrip(b"\0").decode()
        if name.startswith("ldo"):
            dependency = "vdd-l" + name[3:] + "-supply"
        elif name.startswith("smps"):
            dependency = "vdd-s" + name[4:] + "-supply"
        else:
            raise ValueError(f"unexpected regulator {path}")
        upstream = nodes[bus].get(dependency)
        return {
            "node": path,
            "pmic": pmic,
            "minimum_uv": cells(props["regulator-min-microvolt"])[0],
            "maximum_uv": cells(props["regulator-max-microvolt"])[0],
            "parent_supply_node": phandles[upstream] if upstream else None,
        }, controller

    supplies = {}
    controllers = set()
    for name, path in (("radio", WIFI_PMU), ("phy", phy)):
        group = {}
        for key, value in nodes[path].items():
            if key.endswith("-supply"):
                group[key], controller = rail(value)
                controllers.add(controller)
        supplies[name] = group
    if len(supplies["radio"]) != 6 or len(supplies["phy"]) != 2 or len(controllers) != 1:
        raise ValueError("unexpected WCN7860 and QMP supply topology")
    rsc = nodes[controllers.pop()]
    drv, = cells(rsc["qcom,drv-id"])
    windows = list(struct.iter_unpack(">QQ", rsc["reg"]))
    tcs, = cells(rsc["qcom,tcs-offset"])
    pools = list(struct.iter_unpack(">II", rsc["qcom,tcs-config"]))
    return {
        "phy": phy,
        "supplies": supplies,
        "rpmh": {"drv": drv, "window": windows[drv], "tcs_offset": tcs, "tcs_pools": pools},
        "command_db": struct.unpack(">QQ", nodes["/reserved-memory/aop-cmd-db@81c60000"]["reg"]),
    }


def verify_hardware(image):
    _, _, dtb = unpack(image.read_bytes())
    nodes = dict(parse(dtb))
    controller, bridge, radio = (nodes[PCIE + name] for name in ("", "/pcie@0", "/pcie@0/wifi@0"))
    windows = controller["reg-names"].rstrip(b"\0").decode().split("\0")
    registers = dict(zip(windows, struct.iter_unpack(">QQ", controller["reg"]), strict=True))
    clocks = cells(controller["clocks"])
    iommu_map = cells(controller["iommu-map"])
    if (
        controller["status"] != b"okay\0"
        or cells(controller["num-lanes"]) != (2,)
        or radio["compatible"] != b"pci17cb,110e\0"
        or cells(radio["reg"]) != (0x10000, 0, 0, 0, 0)
        or registers["parf"] != (0x01C00000, 0x3000)
        or registers["dbi"] != (0x40000000, 0xF1D)
        or registers["config"] != (0x40100000, 0x100000)
        or cells(bridge["reset-gpios"])[1:] != (102, 1)
        or cells(bridge["wake-gpios"])[1:] != (104, 0)
        or cells(nodes[WIFI_PMU]["wlan-enable-gpios"])[1:] != (16, 0)
        or len(set(clocks[0::2])) != 1
        or clocks[1::2] != (37, 39, 40, 45, 46, 14, 0, 12)
        or len(iommu_map) != 8
        or iommu_map[0::4] != (0, 0x100)
        or iommu_map[2::4] != (0x1400, 0x1401)
        or iommu_map[3::4] != (1, 1)
    ):
        raise ValueError("PCIe resources differ from OPD2413 Wi-Fi inputs")
    return {"endpoint": "0000:01:00.0 17cb:110e", "sid": "0x1401",
            "windows": registers, "power": power_inputs(nodes, bridge)}


def verify_firmware(packaging):
    manifest = json.loads((packaging / "firmware-manifest.json").read_text(encoding="utf-8"))
    available = {}
    for entry in manifest["files"]:
        name = entry["install"].removeprefix(FIRMWARE)
        if not entry["install"].startswith(FIRMWARE) or name not in RUNTIME_FILES:
            continue
        data = (packaging / "firmware" / entry["install"]).read_bytes()
        digest = hashlib.sha256(data).hexdigest()
        if len(data) != entry["size"] or digest != entry["sha256"]:
            raise ValueError(f"{name} differs from the Linux firmware manifest")
        available[name] = digest
    if available.keys() != RUNTIME_FILES:
        raise ValueError(f"firmware manifest missing {sorted(RUNTIME_FILES - available.keys())}")
    return available


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("linux_packaging", type=Path)
    args = parser.parse_args()
    report = {"hardware": verify_hardware(args.image), "firmware_sha256": verify_firmware(args.linux_packaging)}
    print(json.dumps(report, indent=2))
