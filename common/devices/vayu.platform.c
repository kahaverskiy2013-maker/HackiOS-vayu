/*
 * vayu: POCO X3 Pro (Qualcomm SM8150-AC / Snapdragon 860).
 *
 * Written by hand from the phone's own device tree, which Project Silicium ships with its UEFI port:
 * Mu-Silicium/Resources/DTBs/vayu.dts (the same file new-device.sh would have read from a .dtb).
 * Paste next to platform_redwood in xnuloader/loader.c and add &platform_vayu to platforms[].
 * Every value is explained in docs/PORTING.md ("The loader").
 *
 * VERIFY ON THE FIRST RUN: the loader prints "display W x H at <fb_base>" -- if that address is not
 * 0x9c000000, the loader will not match this platform at all and will fall back to QEMU's ramfb.
 */
static const struct platform platform_vayu = {
	.name = "vayu",
	/*
	 * One window over the SoC's peripherals (SM8150 keeps them below 0x1c000000; the same window as
	 * redwood's covers GIC, TLMM, UFS, MDSS, PMIC and the GPU). Non-zero base: XNU treats a zero SoC
	 * base as "no SoC" and skips clock setup.
	 */
	.io_base = 0x00400000, .io_size = 0x3FC00000,
	/* DT: interrupt-controller@17a00000, reg = <0x17a00000 0x10000 0x17a60000 0x100000> */
	.gic_dist = 0x17a00000, .gic_redist = 0x17a60000,
	.uart = 0,                       /* no PL011 on the phone; the debug UART is GENI at 0xa90000 */
	.log_other_cpu = 1,
	/* DT: cpu@0 .. cpu@700, MPIDR's second affinity field (0x100, 0x200, ...) */
	.cores = 8, .core_shift = 8,
	/* DT: capacity-dmips-mhz 0x400 on cpu@0..300 (Cortex-A55), 0x6cc on cpu@400..700 (Cortex-A76) */
	.small_cores = 0x0f,
	/* DT: reserved-memory/cont_splash_region@9c000000, 1080x2400 -- what the UEFI's GOP points at */
	.fb_base = 0x9c000000,
};
