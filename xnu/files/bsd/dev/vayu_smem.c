/*
 * vayu_smem.c -- SMEM and the modem's SMP2P (vayu's Wi-Fi, step 4).
 *
 * SMEM at 0x86000000; the SMP2P pair dt qcom,smp2p-modem@1799000c: qcom,smem = <0x1b7 0x1a7>,
 * qcom,ipc = <0x1af 0 0x0e> -- bit 14 of the APCS IPC word at 0x17c0000c. A probe found the
 * items at 0x2b0000 and 0x2b1000, past the 2 MB the DT reserves, so 4 MB are mapped, and that
 * the in item had bit 0 set (dt qcom,smp2p-wlan-1-in: force-fatal-error) because the modem had
 * been started before SMP2P was up. Hence vayu_smem_up(), called before PAS (vayu_wifi.c).
 *
 * wifi_smem=1 reads only; wifi_smem=2 also says "the AP is up" and watches the in item.
 */

#include <kern/clock.h>
#include <libkern/libkern.h>
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
static void dump_smem(vm_offset_t);
static bool part_lookup(vm_offset_t, uint32_t, vm_offset_t *, uint32_t *);
static void probe_items(vm_offset_t);
static int smp2p_out_make(vm_offset_t, vm_offset_t *);
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/types.h>

#define SMEM_PHYS	0x86000000u	/* dt smem@86000000 */
#define SMEM_MAP	0x00400000u	/* the items sit at 0x2b0000, past the DT's 2 MB */
#define SMEM_TOC	0xd0u		/* magic, version, num_entries, reserved[5] */
#define SMEM_ENTRY_SIZE	16u		/* allocated, offset, size */
#define SMP2P_HDR	0x10u		/* unknown, entries, bits, reserved */
#define APCS_PHYS	0x17c0000cu	/* dt syscon@17c0000c */
#define APCS_BIT	14u		/* qcom,ipc = <0x1af 0 0x0e> */
#define ITEM_OUT	0x1b3u		/* qcom,smem = <0x1b7 0x1a7> */
#define ITEM_IN		0x1acu
#define SMEM_TOC_MAGIC	0x434f5424u	/* "$TOC" */
#define SMEM_PART_MAGIC	0x54525024u	/* "$PRT" */
#define SMEM_CANARY	0xa5a5u

static void legacy_test(vm_offset_t);

static uint32_t
r32(vm_offset_t a)
{
	return *(volatile uint32_t *)a;
}

static void
w32(vm_offset_t a, uint32_t v)
{
	*(volatile uint32_t *)a = v;
}


static bool
item_at(vm_offset_t smem, uint32_t n, vm_offset_t *item, uint32_t *size)
{
	vm_offset_t e = smem + SMEM_TOC + n * SMEM_ENTRY_SIZE;
	uint32_t off;

	if (r32(e) == 0) {
		return part_lookup(smem, n, item, size);
	}
	off = r32(e + 4);
	*size = r32(e + 8);
	*item = smem + off;
	return true;
}

/* "the AP is up": bit 0 of our out item, then ring the modem through the APCS word. */
int
vayu_smem_up(void)
{
	vm_offset_t smem, apcs, out = 0;
	uint32_t size = 0;

	smem = ml_io_map_wcomb(SMEM_PHYS, SMEM_MAP);
	if (smem == 0 || (!item_at(smem, ITEM_OUT, &out, &size) && smp2p_out_make(smem, &out) != 0)) {
		return -1;
	}
	apcs = ml_io_map_wcomb(APCS_PHYS, 4);
	if (apcs == 0) {
		return -1;
	}
	w32(out + 36u, 1u);
	w32(apcs, 1u << APCS_BIT);
	return 0;
}

/* What the modem says back: the in item's first word, whenever it changes. */
void
vayu_smem_watch(uint32_t ms)
{
	vm_offset_t smem, in = 0;
	uint32_t size = 0, i, v, last;

	smem = ml_io_map_wcomb(SMEM_PHYS, SMEM_MAP);
	if (smem == 0 || !item_at(smem, ITEM_IN, &in, &size)) {
		return;
	}
	in += 36u;
	last = r32(in);
	printf("vayu-smem: watch: in %#x\n", last);
	for (i = 0; i < ms / 100; i++) {
		delay_for_interval(100, NSEC_PER_MSEC);
		v = r32(in);
		if (v != last) {
			printf("vayu-smem: watch: in %#x at %u ms\n", v, (i + 1) * 100);
			last = v;
		}
	}
	printf("vayu-smem: watch: done, in %#x\n", last);
}

static void
show(vm_offset_t smem, uint32_t n, const char *what)
{
	vm_offset_t item = 0;
	uint32_t size = 0, i;

	if (!item_at(smem, n, &item, &size)) {
		printf("vayu-smem: item %#x (%s): not allocated\n", n, what);
		return;
	}
	printf("vayu-smem: item %#x (%s): hdr %#x %u %u %#x\n", n, what, r32(item), r32(item + 4),
	    r32(item + 8), r32(item + 12));
	for (i = 0; i < 4; i++) {
		printf("vayu-smem: item %#x (%s): w%d = %#x\n", n, what, i, r32(item + SMP2P_HDR + i * 4));
	}
}

void
vayu_smem_init(void)
{
	uint32_t mode = 0;
	vm_offset_t smem, apcs;

	if (!PE_parse_boot_argn("wifi_smem", &mode, sizeof(mode)) || mode == 0) {
		return;
	}
	printf("vayu-smem: SMEM at %#x, mode %u\n", SMEM_PHYS, mode);
	smem = ml_io_map_wcomb(SMEM_PHYS, SMEM_MAP);
	if (smem == 0) {
		printf("vayu-smem: map failed\n");
		return;
	}
	printf("vayu-smem: header %#x %#x %u\n", r32(smem), r32(smem + 4), r32(smem + 8));
	if (mode < 3) show(smem, ITEM_OUT, "out");
	if (mode < 3) show(smem, ITEM_IN, "in");
	apcs = ml_io_map_wcomb(APCS_PHYS, 4);
	if (apcs != 0) {
		printf("vayu-smem: APCS %#x = %#x\n", APCS_PHYS, r32(apcs));
	}
	if (mode >= 3) {
		dump_smem(smem);
	}
	if (mode == 4) {
		legacy_test(smem);
	}
	if (mode == 2) {
		vayu_smem_up();
		vayu_smem_watch(2000);
	}
}
static void dump_smem(vm_offset_t s){uint32_t i;printf("vayu-smem: hdr %#x %#x %#x %#x %#x %#x\n",r32(s),r32(s+4),r32(s+8),r32(s+0xc0),r32(s+0xc4),r32(s+0xc8));printf("vayu-smem: toc %#x %#x %#x\n",r32(s+0xd0),r32(s+0x1ff000),r32(s+0x1ff008));for(i=0;i<17;i++)printf("vayu-smem: e%u %#x %#x %#x\n",i,r32(s+0x1ff020+i*48),r32(s+0x1ff024+i*48),r32(s+0x1ff02c+i*48));printf("vayu-smem: sbl %#x",r32(s+0x5c));printf(" p8 %#x %#x %#x %#x %#x %#x",r32(s+0x167000),r32(s+0x167004),r32(s+0x167008),r32(s+0x16700c),r32(s+0x167010),r32(s+0x167014));probe_items(s);}
static bool
part_lookup(vm_offset_t s, uint32_t it, vm_offset_t *f, uint32_t *z)
{
    vm_offset_t t = s + 0x1ff000u;
    uint32_t n, i, o, p, u, a, h, d, g;

    if (r32(t) != SMEM_TOC_MAGIC) {
        return false;
    }
    n = r32(t + 8);
    if (n > 17) {
        n = 17;
    }
    for (i = 0; i < n; i++) {
        o = r32(t + 0x20 + i * 48);
        p = r32(t + 0x24 + i * 48);
        if (o == 0 || p == 0 || o + p > 0x200000u) {
            continue;
        }
        if (r32(s + o) != SMEM_PART_MAGIC) {
            continue;
        }
        u = r32(s + o + 12);
        if (u > p) {
            continue;
        }
        for (a = 0x20, g = 0; a + 16 <= u && g++ < 4096; ) {
            h = r32(s + o + a);
            d = r32(s + o + a + 8);
            if ((h & 0xffffu) != SMEM_CANARY || (h >> 16) > p) {
                break;
            }
            if ((h >> 16) == it) {
                *f = s + o + a + 16 + (d >> 16);
                *z = r32(s + o + a + 4) - (d & 0xffffu);
                return true;
            }
            a += 16 + (d >> 16) + r32(s + o + a + 4);
        }
    }
    return false;
}
static void
probe_items(vm_offset_t s)
{
    static const uint32_t items[] = { 0x1b3, 0x1ac, 0x1b7, 0x1a7, 478, 479, 480 };
    unsigned i;

    for (i = 0; i < sizeof(items) / sizeof(items[0]); i++) {
        vm_offset_t f = 0;
        uint32_t z = 0;

        if (item_at(s, items[i], &f, &z)) {
            printf("vayu-smem: item %u: %u bytes at %#lx\n", items[i], z, (unsigned long)(f - s));
        } else {
            printf("vayu-smem: item %u: not found\n", items[i]);
        }
    }
}
static int
smem_alloc(vm_offset_t s, uint32_t item, uint32_t size, vm_offset_t *data)
{
    vm_offset_t p = s + 0x167000u;
    uint32_t psize = r32(p + 8), free = r32(p + 12), at, al, pad, need, cached;
    if (r32(p) != SMEM_PART_MAGIC || r32(p + 4) != 0x00010000u) {
        return -1;
    }
    if (free < 0x20 || free > psize) {
        return -1;
    }
    at = 0x20;
    while (at + 16 <= free) {
        uint32_t h = r32(p + at), is = r32(p + at + 4), pd = r32(p + at + 8);
        if ((h & 0xffffu) != SMEM_CANARY || is > psize) {
            break;
        }
        if ((h >> 16) == item) {
            *data = p + at + 16 + (pd >> 16);
            return 0;
        }
        at += 16 + (pd >> 16) + is;
    }
    al = (size + 7) & ~7u;
    pad = al - size;
    need = 16 + al;
    cached = r32(p + 16);
    if (cached == 0 || cached > psize) {
        cached = psize;
    }
    if (at + need > cached) {
        return -1;
    }
    w32(p + at, SMEM_CANARY | item << 16);
    w32(p + at + 4, al);
    w32(p + at + 8, pad);
    w32(p + at + 12, 0);
    w32(p + 12, at + need);
    *data = p + at + 16;
    return 0;
}
bool
vayu_smem_item(vm_offset_t s, uint32_t n, vm_offset_t *item, uint32_t *size)
{
    return item_at(s, n, item, size);
}

int
vayu_smem_alloc(vm_offset_t s, uint32_t item, uint32_t size, vm_offset_t *data)
{
    return smem_alloc(s, item, size, data);
}

static int
smp2p_out_make(vm_offset_t s, vm_offset_t *out)
{
    vm_offset_t d;
    if (smem_alloc(s, ITEM_OUT, 340, &d) != 0) {
        return -1;
    }
    w32(d + 0, 0x504d5324u);
    w32(d + 4, 0x00000101u);
    w32(d + 8, 0x00010000u);
    w32(d + 12, 0x00010010u);
    w32(d + 16, 0);
    w32(d + 20, 0x7473616du);
    w32(d + 24, 0x6b2d7265u);
    w32(d + 28, 0x656e7265u);
    w32(d + 32, 0x0000006cu);
    w32(d + 36, 1u);
    *out = d;
    return 0;
}
int
legacy_alloc(vm_offset_t s, uint32_t item, uint32_t size, vm_offset_t *data)
{
    vm_offset_t e = s + 0xd0u + item * 16u;
    uint32_t off, cur, al;

    if (r32(e) != 0) {
        off = r32(e + 4);
        *data = s + off;
        return 0;
    }
    cur = r32(s + 0xc4);
    if (cur < 0x20d0u || cur > 0x15f000u) {
        cur = 0x2100u;
    }
    al = (size + 7) & ~7u;
    if (cur + al > 0x15f000u) {
        return -1;
    }
    w32(e, 1);
    w32(e + 4, cur);
    w32(e + 8, al);
    w32(e + 12, 0);
    w32(s + 0xc4, cur + al);
    *data = s + cur;
    return 0;
}
static void
legacy_test(vm_offset_t s)
{
    vm_offset_t d = 0;
    if (legacy_alloc(s, 478, 32, &d) == 0) {
        printf("vayu-smem: legacy 478 at %#lx\n", (unsigned long)(d - s));
    } else {
        printf("vayu-smem: legacy 478 failed\n");
    }
    if (legacy_alloc(s, 479, 0x1000, &d) == 0) {
        printf("vayu-smem: legacy 479 at %#lx\n", (unsigned long)(d - s));
    } else {
        printf("vayu-smem: legacy 479 failed\n");
    }
    probe_items(s);
}
