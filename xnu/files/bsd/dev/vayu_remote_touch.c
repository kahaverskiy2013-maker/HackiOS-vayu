/*
 * Touches typed on the PC, carried to the phone by the loader (sys/redwood_input.h).
 *
 * The phone's own touch screen is a Novatek NT36672C behind GENI SPI (vayu_touch.c). While
 * that driver cannot talk to the chip, the screen can still be driven from the host: the
 * loader watches USB while a kernel runs, so "oem touch down|move|up FINGER X Y" and
 * "oem touch button NAME" (the PC side: tools/vayu-touch.py) push samples into a ring in a
 * page both sides can see, and this file turns them into the same records a driver would
 * post. The loader hands the page's address over as touch_shared_pa=0x... on the command line.
 *
 * No interrupt is used; the ring is looked at every POLL_MS. The loader is the only producer
 * and this file the only consumer, so head and tail need nothing but release/acquire stores.
 */
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/redwood_input.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);

#define LOADER_TOUCH_MAGIC      0x214843554f545844ULL   /* "DXTOUCH!" */
#define LOADER_TOUCH_VERSION    1
#define LOADER_TOUCH_SAMPLES    64
#define LOADER_PAGE_SIZE        0x1000
#define POLL_MS                 8

struct loader_touch_sample {
	uint32_t type, finger, x, y;
};

struct loader_touch {
	uint64_t magic;
	uint32_t version, size;
	uint32_t head, tail;            /* head: ours; tail: the loader's */
	uint32_t poll_us;
	uint32_t reserved;
	struct loader_touch_sample ring[LOADER_TOUCH_SAMPLES];
};

static volatile struct loader_touch *shared_touch;
static uint64_t remote_samples;
#define NOTE_POLLS      3750    /* one line in the log every ~30 s, to see the poller alive */

/* Everything the loader has put in the ring since last time. */
static void
remote_drain(void)
{
	uint32_t head, tail;

	head = __atomic_load_n(&shared_touch->head, __ATOMIC_ACQUIRE);
	tail = __atomic_load_n(&shared_touch->tail, __ATOMIC_ACQUIRE);
	while (head != tail) {
		const struct loader_touch_sample *s = &shared_touch->ring[head % LOADER_TOUCH_SAMPLES];

		redwood_touch_post(s->type, s->finger, s->x, s->y);
		head++;
		remote_samples++;
		__atomic_store_n(&shared_touch->head, head, __ATOMIC_RELEASE);
	}
}

/*
 * A thread of its own, not a thread_call that re-arms itself: when a callback of another
 * thread call wedges, the thread call thread stops running everyone else's, and the ring is
 * then read by nobody at all -- which is exactly what "touches stopped arriving after a while"
 * looked like. assert_wait_deadline() is woken by the timer itself, so this loop keeps going
 * even then.
 */
static void
remote_thread_main(__unused void *p0, __unused wait_result_t result)
{
	uint32_t polls = 0;
	uint64_t deadline;

	if (shared_touch == NULL) {
		thread_terminate(current_thread());
		return;
	}
	for (;;) {
		remote_drain();
		if (++polls % NOTE_POLLS == 0) {
			printf("vayu-remote-touch: %u polls, %llu samples so far\n", polls, remote_samples);
		}
		clock_interval_to_deadline(POLL_MS, NSEC_PER_MSEC, &deadline);
		if (assert_wait_deadline((event_t)&remote_thread_main, THREAD_UNINT, deadline) == THREAD_WAITING) {
			thread_block(THREAD_CONTINUE_NULL);
		}
	}
}

void
vayu_remote_touch_init(void)
{
	uint64_t pa = 0;
	vm_offset_t page;
	thread_t thread;
	boolean_t got = PE_parse_boot_argn("touch_shared_pa", &pa, sizeof(pa));

	printf("vayu-remote-touch: init: parsed %d, pa %#llx\n", got, pa);
	if (!got || pa == 0) {
		return;
	}
	page = ml_io_map((vm_offset_t)(pa & ~(uint64_t)(LOADER_PAGE_SIZE - 1)), LOADER_PAGE_SIZE);
	if (page == 0) {
		printf("vayu-remote-touch: cannot map the loader's page at %#llx\n", pa);
		return;
	}
	shared_touch = (volatile struct loader_touch *)(page + (pa & (LOADER_PAGE_SIZE - 1)));
	if (shared_touch->magic != LOADER_TOUCH_MAGIC || shared_touch->version != LOADER_TOUCH_VERSION ||
	    shared_touch->size < sizeof(struct loader_touch)) {
		printf("vayu-remote-touch: bad page at %#llx (magic %#llx version %u size %u)\n", pa,
		    shared_touch->magic, shared_touch->version, shared_touch->size);
		shared_touch = NULL;
		return;
	}
	printf("vayu-remote-touch: the loader's touch ring at pa %#llx, looked at every %d ms "
	    "(PC: tools/vayu-touch.py)\n", pa, POLL_MS);
	if (kernel_thread_start(remote_thread_main, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		printf("vayu-remote-touch: no thread to look at the ring\n");
	}
}
