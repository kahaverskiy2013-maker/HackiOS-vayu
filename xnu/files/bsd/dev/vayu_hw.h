/*
 * The POCO X3 Pro (Xiaomi "vayu", SM8150) as this kernel sees it: where every block of
 * registers is and which pins the devices sit on.
 *
 * Sources, so that any number here can be checked again:
 *   vayu.dts            the phone's device tree, as shipped in the Mu-Silicium port
 *                       (Resources/DTBs/vayu.dtb, decompiled)
 *   vayu-DSDT.dsl       the ACPI tables Mu-Silicium builds for this phone (Silicium-ACPI,
 *                       Platforms/Xiaomi/vayu/Decompiled); the only source that says which
 *                       serial engine the touch controller is on
 *   gcc-sm8150.c        the vendor kernel's clock driver, for the serial engine's clock
 *   nt36xxx.c           the vendor kernel's touch driver (drivers/input/touchscreen/nt36672c)
 *
 * Sizes are the register windows to map. Everything is physical.
 */
#ifndef _VAYU_HW_H_
#define _VAYU_HW_H_

/* ---- the application processor's peripherals -------------------------------------------- */

#define VAYU_TLMM_PHYS          0x03000000UL    /* pinctrl@03000000, 0xdc2000 bytes */
#define VAYU_TLMM_SIZE          0x0DC2000UL
#define VAYU_GCC_PHYS           0x00100000UL    /* the global clock controller */
#define VAYU_GCC_SIZE           0x00060000UL
#define VAYU_RSC_PHYS           0x18220000UL    /* RPMh: the application processor's command slots */
#define VAYU_RSC_SIZE           0x00010000UL
#define VAYU_CMD_DB_PHYS        0x80860000UL    /* RPMh's table of resource names and addresses */
#define VAYU_CMD_DB_SIZE        0x00020000UL

/* ---- storage ---------------------------------------------------------------------------- */

#define VAYU_UFS_HC_PHYS        0x01D84000UL    /* ufshc@1d84000, 0x2500 bytes */
#define VAYU_UFS_HC_SIZE        0x00002500UL
#define VAYU_UFS_ICE_PHYS       0x01D90000UL    /* ufsice@1d90000, 0x8000 bytes */
#define VAYU_UFS_ICE_SIZE       0x00008000UL
#define VAYU_UFS_PHY_PHYS       0x01D87000UL    /* ufsphy_mem@1d87000, 0xda8 bytes */
#define VAYU_UFS_PHY_SIZE       0x00000DA8UL

/* ---- display ---------------------------------------------------------------------------- */

#define VAYU_MDSS_PHYS          0x0AE00000UL    /* mdss_mdp@ae00000, 0x84208 bytes */
#define VAYU_MDSS_SIZE          0x00084208UL
#define VAYU_DSI0_CTRL_PHYS     0x0AE94000UL    /* mdss_dsi_ctrl0@ae94000, 0x400 bytes */
#define VAYU_DSI0_CTRL_SIZE     0x00000400UL
#define VAYU_DSI0_PHY_PHYS      0x0AE94400UL    /* mdss_dsi_phy0@ae94400, 0x760 bytes */
#define VAYU_DSI0_PHY_SIZE      0x00000760UL

/* ---- graphics --------------------------------------------------------------------------- */

#define VAYU_GPU_PHYS           0x02C00000UL    /* kgsl-3d0@2C00000: the Adreno 640 itself, 0x40000 */
#define VAYU_GPU_SIZE           0x00040000UL
#define VAYU_GPMU_PHYS          0x02C6A000UL    /* gmu@2C6A000: its power management unit, 0x30000 */
#define VAYU_GPMU_SIZE          0x00030000UL
#define VAYU_GPUCC_PHYS         0x02C90000UL    /* gpucc@2c90000: its clock controller, 0x9000 */
#define VAYU_GPUCC_SIZE         0x00009000UL
#define VAYU_GPU_SMMU_PHYS      0x02CA0000UL    /* kgsl-smmu@02ca0000, 0x10000 */
#define VAYU_GPU_SMMU_SIZE      0x00010000UL

/* ---- power ------------------------------------------------------------------------------ */

#define VAYU_SPMI_PHYS          0x0C440000UL    /* spmi@c440000: the arbiter for PM8150/8150B/8150L */
#define VAYU_SPMI_SIZE          0x00001100UL

/* ---- the touch screen's serial engine --------------------------------------------------- */

/*
 * ACPI calls it SP18: 0x00C80000, 0x4000 bytes, GSI interrupt 405 (0x195). That is serial
 * engine 0 of QUPv3 instance 2 (the "wrap 2" group whose SE clocks live at GCC 0x1e000).
 * The device tree agrees about the chip and the pins: Novatek NVT-ts-spi, INT on GPIO 122
 * (active low, pulled up), RESET on GPIO 12, chip select on GPIO 58 with the "qup17"
 * function, and the bus at 10 MHz (0x989680).
 */
#define VAYU_TS_SE_PHYS         0x00C80000UL
#define VAYU_GSI_PHYS           0x00C00000UL    /* gpi_dma2, the SoC's GSI DMA (mainline sm8150.dtsi) */
#define VAYU_GSI_SIZE           0x00060000UL
#define VAYU_TS_SE_SIZE         0x00004000UL
#define VAYU_TS_IRQ             405
#define VAYU_TS_SPI_HZ          10000000        /* novatek,spi-max-frequency */

#define VAYU_TS_INT_GPIO        122
#define VAYU_TS_RESET_GPIO      12
#define VAYU_TS_CS_GPIO         58
#define VAYU_TS_SPI_PINS        55, 56, 57, 58  /* "qup17", in the device tree's pinctrl groups */
#define VAYU_TS_PIN_FUNCTION    1               /* pinctrl-sm8150: gpio 0, then qup17 */

/*
 * The serial engine's clock: the touch's SE is SE17, that is
 * The touch sits on QUP2 SE0 (0xC80000); the Xiaomi tree calls it "SE17" and
 * papers its GCC_QUPV3_WRAP2_S0_CLK in gcc-sm8150.c (halt 0x1e144, vote
 * 0x52014 bit 4: GCC enumerates the branches from 0, one per engine).
 * S1 ("SE18") at 0x1e274 is the neighbour and answers for nothing here.
 */
#define VAYU_GCC_SE_VOTE        0x52014         /* bits: 1 s_ahb, 2 m_ahb, 0..9 SE16..SE21 */
#define VAYU_GCC_SE_VOTE_BITS   ((1u << 1) | (1u << 2) | (1u << 4))
#define VAYU_GCC_SE0_CBCR       0x1E144         /* bit 31: the branch is off */
#define VAYU_GCC_SE0_CMD        0x1E148         /* bit 0: take the new configuration */
#define VAYU_GCC_SE0_CFG        0x1E158         /* [4:0] divider, [10:8] source, [13:12] mode */
#define VAYU_GCC_SE0_DFSR       0x1E15C         /* bit 0: the engine picks a preset rate */
#define VAYU_GCC_SE0_PERF_CFG  0x1E164         /* eight preset rates, 0x10 apart */
#define VAYU_GCC_SE_PERF_STRIDE 0x10

/* ---- the screen ------------------------------------------------------------------------- */

#define VAYU_PANEL_WIDTH        1080
#define VAYU_PANEL_HEIGHT       2400

#endif /* _VAYU_HW_H_ */
