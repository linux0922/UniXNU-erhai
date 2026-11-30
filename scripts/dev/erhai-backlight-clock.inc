#include <mach/vm_prot.h>
#include <arm/memory_types.h>

extern vm_offset_t io_map(vm_map_offset_t, vm_size_t, unsigned int, vm_prot_t, bool);
extern void ml_io_unmap(vm_offset_t, vm_size_t);

static unsigned
erhai_backlight_clock_rows(char rows[4][76])
{
	/* SM8750 GCC starts at 0x100000. The windows are 16 KiB aligned.
	 * Sample only GCC branches. A gated GENI window may not respond. */
	const vm_size_t bytes = 0x4000;
	/* ml_io_unmap releases kernel_map allocations. Request that map here. */
	const vm_offset_t hub = io_map(0x120000, bytes, VM_WIMG_IO, VM_PROT_READ, true);
	const vm_offset_t hub_se = io_map(0x114000, bytes, VM_WIMG_IO, VM_PROT_READ, true);
	const vm_offset_t wrap = io_map(0x11c000, bytes, VM_WIMG_IO, VM_PROT_READ, true);
	const uint32_t clock_off = 1U << 31;
	unsigned running = 0;
	if (hub && hub_se) {
		const volatile uint32_t *regs = (const volatile uint32_t *)hub;
		const volatile uint32_t *se = (const volatile uint32_t *)hub_se;
		const uint32_t serial = se[0x3004 / 4], core = regs[0x3004 / 4], ahb = regs[0x3000 / 4];
		snprintf(rows[0], sizeof(rows[0]), "BL A 980000 se=%08x core=%08x ahb=%08x", serial, core, ahb);
		if (!((serial | core | ahb) & clock_off)) running |= 1;
	} else {
		strlcpy(rows[0], "BL A 980000: GCC map failed", sizeof(rows[0]));
	}
	if (wrap && hub) {
		const volatile uint32_t *se = (const volatile uint32_t *)wrap;
		const volatile uint32_t *ahb = (const volatile uint32_t *)hub;
		const uint32_t serial = se[0x23b8 / 4], master = ahb[0x3298 / 4], slave = ahb[0x329c / 4];
		snprintf(rows[1], sizeof(rows[1]), "BL B 88c000 se=%08x mAHB=%08x sAHB=%08x", serial, master, slave);
		if (!((serial | master | slave) & clock_off)) running |= 2;
	} else {
		strlcpy(rows[1], "BL B 88c000: GCC map failed", sizeof(rows[1]));
	}
	if (wrap) ml_io_unmap(wrap, bytes);
	if (hub_se) ml_io_unmap(hub_se, bytes);
	if (hub) ml_io_unmap(hub, bytes);
	strlcpy(rows[2], "BL XFER clock snapshot, GENI firmware and I2C pending", sizeof(rows[2]));
	strlcpy(rows[3], "BL UI AppleARMBacklight=not attached slider=not tested", sizeof(rows[3]));
	return running;
}

static void
erhai_backlight_engine(vm_offset_t address, char *status, unsigned capacity)
{
	const vm_size_t bytes = 0x4000;
	const vm_offset_t map = io_map(address, bytes, VM_WIMG_IO, VM_PROT_READ, true);
	if (!map) {
		strlcpy(status, "GENI map failed", capacity);
		return;
	}
	const volatile uint32_t *regs = (const volatile uint32_t *)map;
	const uint32_t firmware = regs[0x68 / 4];
	const uint32_t protocol = (firmware >> 8) & 0xff;
	const uint32_t state = regs[0x40 / 4];
	const char *pio = "ready";
	if (protocol != 3) {
		pio = "wrong-fw";
	} else if (!(regs[0x48 / 4] & 1) || !regs[0x278 / 4]) {
		pio = "no-scl";
	} else if ((regs[0x64 / 4] & 1) || regs[0x258 / 4]) {
		pio = "no-fifo";
	} else if ((state & ((1U << 12) | 1U)) || regs[0x610 / 4] ||
	    regs[0x640 / 4] || (regs[0x800 / 4] & 0x0fffffff) ||
	    (regs[0x804 / 4] & 0x01ffffff) || (regs[0x908 / 4] & 3) != 3) {
		pio = "busy";
	}
	snprintf(status, capacity, "fw=%08x pio=%s", firmware, pio);
	ml_io_unmap(map, bytes);
}

static void
erhai_backlight_firmware_row(unsigned running, char rows[4][76])
{
	char a[28] = "clock gated/unavailable", b[28] = "clock gated/unavailable";
	const char *vote_status = "vote=skip";
	uint32_t vote_before = 0;
	if (running & 2) erhai_backlight_engine(0x88c000, b, sizeof(b));
	if (running & 1) {
		erhai_backlight_engine(0x980000, a, sizeof(a));
	} else {
		/* Only request the hub AHB branch when its core and serial clocks are up. */
		const vm_size_t bytes = 0x4000;
		const uint32_t off = 1U << 31, ahb_bit = 1U << 7, hwcg = 1U << 1;
		const vm_offset_t hub = io_map(0x120000, bytes, VM_WIMG_IO, VM_PROT_READ, true);
		const vm_offset_t serial = io_map(0x114000, bytes, VM_WIMG_IO, VM_PROT_READ, true);
		const vm_offset_t votes = io_map(0x150000, bytes, VM_WIMG_IO, VM_PROT_DEFAULT, true);
		vote_status = "map=failed";
		if (hub && serial && votes) {
			const volatile uint32_t *h = (const volatile uint32_t *)hub;
			const volatile uint32_t *s = (const volatile uint32_t *)serial;
			volatile uint32_t *const vote = (volatile uint32_t *)(votes + 0x2008);
			const uint32_t before = *vote;
			vote_before = before;
			const bool ready = !((h[0x3004 / 4] | s[0x3004 / 4]) & off);
			const bool added = ready && !(before & ahb_bit);
			vote_status = ready ? "vote=existing" : "core/SE gated";
			if (added) {
				*vote = before | ahb_bit;
				__asm__ volatile("dsb sy" ::: "memory");
			}
			if (ready && (*vote & ahb_bit)) {
				/* In hardware-gated mode, an idle branch can report CLK_OFF
				 * with a valid vote. Match Qualcomm's branch-ready check. */
				for (unsigned tries = 0; tries < 10 &&
				    (h[0x3000 / 4] & (off | hwcg)) == off; ++tries) {
					IOSleep(1);
				}
				if (!((h[0x3004 / 4] | s[0x3004 / 4]) & off) &&
				    (h[0x3000 / 4] & (off | hwcg)) != off) {
					erhai_backlight_engine(0x980000, a, sizeof(a));
				} else {
					strlcpy(a, "clock vote timeout", sizeof(a));
				}
			}
			if (added) {
				*vote = *vote & ~ahb_bit;
				__asm__ volatile("dsb sy" ::: "memory");
				vote_status = (*vote & ahb_bit) ? "vote=held" : "vote=restored";
			}
		}
		if (votes) ml_io_unmap(votes, bytes);
		if (serial) ml_io_unmap(serial, bytes);
		if (hub) ml_io_unmap(hub, bytes);
	}
	snprintf(rows[2], 76, "BL GENI A %s B %s", a, b);
	snprintf(rows[3], 76, "BL XFER %s before=%08x I2C pending UI not attached", vote_status, vote_before);
}
