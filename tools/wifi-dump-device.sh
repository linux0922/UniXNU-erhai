#!/system/bin/sh
# Collect the register and driver state of a *working* WCN7860 on this tablet, so the UniXNU port
# has a target to match instead of a guess. Runs on the device; needs root (Magisk).
#
# Everything lands in $OUT as plain text; nothing is written outside it.
OUT=/data/local/tmp/wifidump
rm -rf "$OUT"
mkdir -p "$OUT"

say() { echo "== $*" ; }

# ---------------------------------------------------------------- identity
{
  getprop ro.product.device
  getprop ro.product.model
  getprop ro.build.display.id
  uname -a
  id
} > "$OUT/identity.txt" 2>&1

# ---------------------------------------------------------------- PCI
say "pci devices" > "$OUT/pci.txt"
for d in /sys/bus/pci/devices/*; do
  v=$(cat "$d/vendor" 2>/dev/null)
  p=$(cat "$d/device" 2>/dev/null)
  [ -n "$v" ] || continue
  echo "$(basename "$d") vendor=$v device=$p class=$(cat "$d/class" 2>/dev/null)" >> "$OUT/pci.txt"
done
cat "$OUT/pci.txt"

# The Wi-Fi endpoint: Qualcomm 17cb:110e on this board. Dump its config space verbatim; the MSI
# capability and the BARs are parsed on the host, where a mistake is visible instead of silent.
for d in /sys/bus/pci/devices/*; do
  v=$(cat "$d/vendor" 2>/dev/null)
  case "$v" in
    0x17cb)
      name=$(basename "$d")
      cat "$d/config" 2>/dev/null | od -An -tx1 -v > "$OUT/$name.config.hex"
      cp "$d/resource" "$OUT/$name.resource" 2>/dev/null
      echo "$name" > "$OUT/wifi-bdf.txt"
      # Driver state: which driver bound it, and what the kernel says about it.
      readlink -f "$d/driver" > "$OUT/$name.driver.txt" 2>&1
      ;;
  esac
done

# ---------------------------------------------------------------- memory map and interrupts
grep -iE "pcie|parf|smmu|ipa|mhi" /proc/iomem > "$OUT/iomem.txt" 2>&1
grep -iE "mhi|wlan|wifi|pcie|ipa|cnss|smmu" /proc/interrupts > "$OUT/interrupts.txt" 2>&1

# ---------------------------------------------------------------- kernel log
dmesg > "$OUT/dmesg.txt" 2>&1
grep -iE "mhi|cnss|wlan|ipa|qcom,pcie|iommu|smmu" "$OUT/dmesg.txt" > "$OUT/dmesg-wifi.txt" 2>&1

# ---------------------------------------------------------------- driver internals
lsmod > "$OUT/lsmod.txt" 2>&1
ls -l /sys/bus/mhi/devices 2>/dev/null > "$OUT/mhi-devices.txt"
for f in /sys/bus/mhi/devices/*/*; do
  [ -f "$f" ] || continue
  echo "$f: $(cat "$f" 2>/dev/null | head -c 200)" >> "$OUT/mhi-devices.txt" 2>&1
done

# Whatever the MHI/IPA drivers expose in debugfs: the working driver's own view of the endpoint.
for d in /sys/kernel/debug/mhi* /sys/kernel/debug/ipa* /sys/kernel/debug/cnss* /sys/kernel/debug/wlan*; do
  [ -e "$d" ] || continue
  echo "### $d" >> "$OUT/mhi-debugfs.txt"
  ls -l "$d" >> "$OUT/mhi-debugfs.txt" 2>&1
  for f in "$d"/*; do
    [ -f "$f" ] || continue
    echo "--- $f" >> "$OUT/mhi-debugfs.txt"
    head -c 4000 "$f" >> "$OUT/mhi-debugfs.txt" 2>&1
    echo >> "$OUT/mhi-debugfs.txt"
  done
done

# arm-smmu-v3 debugfs: the stream table is the thing the port has to reproduce.
for d in /sys/kernel/debug/arm-smmu-v3 /sys/kernel/debug/arm_smmu_v3 /sys/kernel/debug/iommu; do
  [ -e "$d" ] || continue
  echo "### $d" >> "$OUT/smmu.txt"
  ls -l "$d" >> "$OUT/smmu.txt" 2>&1
  for f in "$d"/*; do
    [ -f "$f" ] || continue
    echo "--- $f" >> "$OUT/smmu.txt"
    cat "$f" >> "$OUT/smmu.txt" 2>&1
  done
done

# Wi-Fi power rails as the vendor driver leaves them: the port votes these by hand, so the values
# after a working association are the reference.
for d in /sys/class/regulator/regulator.*; do
  n=$(cat "$d/name" 2>/dev/null)
  case "$n" in
    *smpd*|*smpf*|*pcie*|*wlan*|*wifi*|*mx*)
      echo "$n $(cat "$d/state" 2>/dev/null) $(cat "$d/microvolts" 2>/dev/null)" >> "$OUT/regulators.txt"
      ;;
  esac
done

# Device tree: the iommus property of the PCIe node is the SID the port must program.
for n in /proc/device-tree/soc*/*pcie* /proc/device-tree/soc*/pcie*; do
  [ -e "$n" ] || continue
  echo "### $n" >> "$OUT/devicetree.txt"
  ls "$n" >> "$OUT/devicetree.txt" 2>&1
  for p in iommus iommu-map msi-parent reg ranges; do
    [ -e "$n/$p" ] || continue
    echo "--- $p" >> "$OUT/devicetree.txt"
    od -An -tx1 -v "$n/$p" >> "$OUT/devicetree.txt" 2>&1
  done
done

sync
echo "done: $(ls "$OUT" | wc -l) files in $OUT"
