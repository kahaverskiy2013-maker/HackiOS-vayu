/* vayu_glink.c -- GLINK to the modem (vayu Wi-Fi, step 4).
 * Items 478 (descriptor), 479 (our FIFO), 480 (modem FIFO) in the
 * legacy SMEM table. Doorbell: bit 12 of APCS word 0x17c0000c.
 * wifi_glink=1: allocate the items and print them.
 * wifi_glink=2: also queue GLINK VERSION and ring the doorbell.
 */

#include <kern/clock.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/types.h>

extern vm_offset_t ml_io_map_wcomb(vm_offset_t a, vm_size_t n);
extern int legacy_alloc(vm_offset_t s, uint32_t item, uint32_t size, vm_offset_t *d);
extern int vayu_smem_alloc(vm_offset_t s, uint32_t item, uint32_t size, vm_offset_t *d);
extern bool vayu_smem_item(vm_offset_t s, uint32_t n, vm_offset_t *item, uint32_t *size);

#define SMEM_PHYS 0x86000000u
#define SMEM_MAP 0x00400000u
#define TOC 0xd0u
#define FREE 0xc4u
#define DESC 478u
#define TX 479u
#define RX 480u
#define FIFO 0x4000u
#define APCS 0x17c00000u
#define APCS_OFF 0x0cu
#define APCS_BIT 12u

static vm_offset_t smem, apcs;
static uint32_t apcs_off = APCS_OFF, apcs_bit = APCS_BIT;
static uint32_t r32(vm_offset_t a) { return *(volatile uint32_t *)a; }
static void w32(vm_offset_t a, uint32_t v) { *(volatile uint32_t *)a = v; }
static void settle(void) { __asm__ volatile ("dsb sy"); }

static vm_offset_t item(uint32_t n, uint32_t *size)
{
 vm_offset_t e = 0;
 uint32_t z = 0;
 if (!vayu_smem_item(smem, n, &e, &z)) return 0;
 if (size) *size = z;
 return e;
}

static int alloc_item(uint32_t n, uint32_t sz, vm_offset_t *o)
{
 if (vayu_smem_alloc(smem, n, sz, o) == 0) { printf("vayu-glink: %u part\n", n); return 0; }
 if (legacy_alloc(smem, n, sz, o) == 0) { printf("vayu-glink: %u legacy\n", n); return 0; }
 printf("vayu-glink: %u fail\n", n);
 return -1;
}

static uint32_t mode;
static vm_offset_t d, tx;

void vayu_glink_setup(void)
{
 uint32_t size = 0;
 vm_offset_t rx;
 if (!PE_parse_boot_argn("wifi_glink", &mode, sizeof(mode)) || mode == 0) return;
 smem = ml_io_map_wcomb(SMEM_PHYS, SMEM_MAP);
 apcs = ml_io_map_wcomb(APCS, 0x10);
 if (PE_parse_boot_argn("wifi_glink_off", &apcs_off, sizeof(apcs_off)) == 0) apcs_off = APCS_OFF;
 if (PE_parse_boot_argn("wifi_glink_bit", &apcs_bit, sizeof(apcs_bit)) == 0) apcs_bit = APCS_BIT;
 if (smem == 0 || apcs == 0) { printf("vayu-glink: no map\n"); return; }
 printf("vayu-glink: mode %u free %#x apcs %#x/%#x\n", mode, r32(smem + FREE), apcs_off, r32(apcs + apcs_off));
 printf("vayu-glink: apcs words %#x %#x %#x %#x\n", r32(apcs), r32(apcs + 4), r32(apcs + 8), r32(apcs + 0xc));
 if (mode >= 3) {
  d = item(DESC, &size);
  printf("vayu-glink: ro desc %#lx/%#x\n", d ? d - smem : 0, size);
  return;
 }
 printf("vayu-glink: part %#x size %#x free %#x cached %#x\n",
     r32(smem + 0x167000), r32(smem + 0x167008), r32(smem + 0x16700c), r32(smem + 0x167010));
 if (alloc_item(DESC, 32, &d) != 0 || alloc_item(TX, FIFO, &tx) != 0) {
  printf("vayu-glink: alloc failed\n");
  return;
 }
 printf("vayu-glink: desc %#lx tx %#lx\n", d - smem, tx - smem);
 if (mode >= 2) { w32(d + 0, 0); w32(d + 4, 0); w32(d + 8, 0); w32(d + 12, 0); settle(); }
 rx = item(RX, &size);
 printf("vayu-glink: rx %s %#lx size %#x\n", rx ? "there" : "absent", rx ? rx - smem : 0, size);
 if (mode < 2) return;
}

void vayu_glink_run(void)
{
 uint32_t size = 0, i, last;
 vm_offset_t rx;

 if (mode != 2 || d == 0) return;
 {
  struct { uint16_t c, p; uint32_t q; } m = { 0, 1, 1 };
  uint8_t *q = (uint8_t *)&m;
  for (i = 0; i < 8; i++) *(volatile uint8_t *)(tx + i) = q[i];
  settle(); w32(d + 4, 8); settle(); w32(apcs + apcs_off, 1u << apcs_bit); settle();
  printf("vayu-glink: version queued, apcs %#x/%#x\n", apcs_off, r32(apcs + apcs_off));
 }
 last = r32(d);
 for (i = 0; i < 300; i++) {
  delay_for_interval(10, NSEC_PER_MSEC);
  rx = item(RX, &size);
  if (rx != 0 && r32(d + 12) != r32(d + 8) && r32(d + 12) < size) {
   uint32_t at = (uint32_t)(rx - smem) + r32(d + 8);
   printf("vayu-glink: in cmd %u p1 %u p2 %#x\n", *(volatile uint16_t *)(smem + at), *(volatile uint16_t *)(smem + at + 2), r32(smem + at + 4));
  }
  if (r32(d) != last || rx != 0) {
   printf("vayu-glink: %u ms: our tail %#x head %#x their tail %#x head %#x rx %#lx\n", i * 10, r32(d), r32(d + 4), r32(d + 8), r32(d + 12), rx ? rx - smem : 0);
   last = r32(d);
  }
 }
 printf("vayu-glink: done: tail %#x head %#x their tail %#x head %#x\n", r32(d), r32(d + 4), r32(d + 8), r32(d + 12));
}
