# Boot an image

This board runs iPadOS from RAM. Nothing is written to the device: no partition is flashed, no slot is switched,
the Android/Ubuntu install and the boot chain stay untouched. A reboot returns to Android.

## What you need

- OnePlus Pad 2 Pro (OPD2413), bootloader unlocked
- USB cable and a host with `fastboot`
- The matching local iPadOS UFS system volumes already provisioned on the target
- An image assembled for that target (see [desktop assembly](REPRODUCE.md))

## Before you boot

Run the offline check first; it costs seconds and catches the failures that otherwise show up as a black screen:

```bash
tools/verify-build out/erhai.img --against <the image that last booted>
```

A `FAIL` means do not copy it to the device. The lines that matter most:

| line | why it matters |
| --- | --- |
| `FAIL critical argument dropped: …` | a switch the working image needed is gone — typically a black panel |
| `FAIL reservation lost: splash_region` | the device tree no longer keeps the OS off the GOP framebuffer |
| `FAIL no symbols for …` | the code behind a switched-on feature is not in the kernel |
| `NOTE critical argument changed on purpose?` | deliberate change; decide, do not ignore |

## Boot

```bash
fastboot devices                    # check the target serial
fastboot -s SERIAL getvar product   # prints `sun` on this board
fastboot -s SERIAL getvar unlocked  # must print `yes`
fastboot -s SERIAL boot out/erhai-desktop.img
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
- **Loader banner remains on screen**: check the live lines above it. A PID 1 trace confirms XNU has started. Record the last visible stage and `PRESENT frames` count.
- **Stuck at the UniXNU screen**: early kernel start failed (link or prelink), not a driver problem.
- **No fastboot device**: the device is still in iPadOS. Hold power ~15 s, then `adb reboot bootloader`.

## Recovery

`fastboot boot` never changes storage, so there is nothing to undo. If the device is unresponsive, hold power for
15–20 s; it returns to Android with the same data as before.
