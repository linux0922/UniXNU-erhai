# Boot an image

This board runs iPadOS from RAM. Nothing is written to the device: no partition is flashed, no slot is switched,
the Android/Ubuntu install and the boot chain stay untouched. A reboot returns to Android.

## What you need

- OnePlus Pad 2 Pro (OPD2413), bootloader unlocked
- USB cable and a host with `fastboot`
- The image you built (see `docs/BUILD.md`) or received

## Boot

```bash
fastboot devices              # the device id must appear
fastboot getvar product       # prints `sun` on this board
fastboot boot out/erhai.img   # temporary: uploads to RAM and boots it
```

`Sending 'boot.img' … OKAY` / `Booting … OKAY` means the bootloader accepted it. Then watch the screen.

## What success looks like

| Screen | Meaning |
| --- | --- |
| Apple logo, then the lock screen / desktop | kernel booted |
| panel lines `S9 HW …`, `GPU BB o=…`, `NGP x/x/0` | GPU path alive (see `docs/STATUS.md`) |
| backlight lit without touching the slider | the boot-brightness guard works |

A dark panel is not automatically a hang: on early images the system had started with the backlight at zero. If the
panel is black but the device still enumerates on USB, try raising the brightness blind before calling it dead.

## When it does not boot

- **Stuck at the logo**, `retired<=5` and `HID=0`: the GPU fence timed out. Hold power ~15 s to return to Android,
  then retry the same image once; this failure is intermittent.
- **Stuck at `RAM RECOVERY 2 - expanding verified kernel`**: the kernel payload was not packed correctly, rebuild.
- **Stuck at the UniXNU screen**: early kernel start failed (link or prelink), not a driver problem.
- **No fastboot device**: the device is still in iPadOS. Hold power ~15 s, then `adb reboot bootloader`.

## Recovery

`fastboot boot` never changes storage, so there is nothing to undo. If the device is unresponsive, hold power for
15–20 s; it returns to Android with the same data as before.
