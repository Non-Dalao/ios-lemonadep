#include <pexpert/arm64/board_config.h>

#if defined(ARM64_BOARD_CONFIG_SWEET) || defined(ARM64_BOARD_CONFIG_LEMONADEP)
#include <kern/misc_protos.h>
#include <kern/cpu_number.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/processor.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern kern_return_t thread_terminate(thread_t);
void sweet_cpufreq_init(void);

#define EPSS_ENABLE      0x000u
#define EPSS_LUT_FREQ    0x100u
#define EPSS_LUT_ROW     4u
#define EPSS_LUT_MAX     40u
#define EPSS_PERF_STATE  0x320u
#define EPSS_XO_HZ       19200000ull

static const struct {
	const char *name;
	uint32_t    pa;
	int         probe_cpu;
	uint64_t    cool_max_hz;
} cf_dom[] = {
	{ "l3",     0x18590000u, -1, 1300000000ull },
	{ "silver", 0x18591000u,  0, 1200000000ull },
	{ "gold",   0x18592000u,  4, 1960000000ull },
	{ "prime",  0x18593000u,  7, 2250000000ull },
};

static uint32_t
cf_rd(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static uint64_t
cf_loop_mhz(void)
{
	uint64_t n = 1ull << 25, t0, t1, ns;
	t0 = mach_absolute_time();
	__asm__ volatile(
		"1: subs %0, %0, #1\n"
		"   b.ne 1b\n"
		: "+r"(n) :: "cc");
	t1 = mach_absolute_time();
	absolutetime_to_nanoseconds(t1 - t0, &ns);
	return ns ? ((1ull << 25) * 1000ull) / ns : 0;
}

static void
cf_probe(const char *when)
{
	for (unsigned d = 0; d < sizeof(cf_dom) / sizeof(cf_dom[0]); d++) {
		if (cf_dom[d].probe_cpu < 0) {
			continue;
		}
		processor_t p = cpu_to_processor(cf_dom[d].probe_cpu);
		if (p == PROCESSOR_NULL) {
			continue;
		}
		thread_bind(p);
		thread_block(THREAD_CONTINUE_NULL);
		uint64_t mhz = cf_loop_mhz();
		printf("SWEET CPUFREQ: %s cpu%d ~%llu MHz (loop, %s)\n",
		    cf_dom[d].name, cpu_number(), mhz, when);
	}
	thread_bind(PROCESSOR_NULL);
	thread_block(THREAD_CONTINUE_NULL);
}

static void
cf_thread(void *arg, wait_result_t wr)
{
	unsigned mode = (unsigned)(uintptr_t)arg;
	(void)wr;

	cf_probe("before");
	for (unsigned d = 0; d < sizeof(cf_dom) / sizeof(cf_dom[0]); d++) {
		vm_offset_t b = ml_io_map(cf_dom[d].pa, 0x1000);
		if (b == 0) {
			printf("SWEET CPUFREQ: %s map failed\n", cf_dom[d].name);
			continue;
		}
		uint32_t en = cf_rd(b, EPSS_ENABLE), cur = cf_rd(b, EPSS_PERF_STATE);
		uint32_t prev_raw = 0;
		uint64_t best_hz = 0;
		int best = -1, rows = 0;
		for (uint32_t i = 0; i < EPSS_LUT_MAX; i++) {
			uint32_t f = cf_rd(b, EPSS_LUT_FREQ + i * EPSS_LUT_ROW);
			if (i > 0 && (f == prev_raw || f == 0)) {
				break;
			}
			prev_raw = f;
			uint32_t lval = f & 0xffu;
			uint64_t hz = EPSS_XO_HZ * lval;
			rows++;
			if (i < 3 || i == 10 || i == 20 || (i > 0 && hz > best_hz)) {
				/* keep log compact */
			}
			bool allowed = (mode == 99) ||
			    (mode == 1 && hz <= cf_dom[d].cool_max_hz) ||
			    (mode >= 2 && mode < 99 && i <= mode - 2);
			if (allowed && hz > best_hz) {
				best_hz = hz;
				best = (int)i;
			}
		}
		printf("SWEET CPUFREQ: %s en=%#x cur=%u rows=%d best=%d (%llu MHz)\n",
		    cf_dom[d].name, en, cur, rows, best, best_hz / 1000000ull);
		if (best < 0 || rows < 2) {
			printf("SWEET CPUFREQ: %s left as is\n", cf_dom[d].name);
			continue;
		}
		*(volatile uint32_t *)(b + EPSS_PERF_STATE) = (uint32_t)best;
		__asm__ volatile("dsb sy" ::: "memory");
		printf("SWEET CPUFREQ: %s -> idx %d, %llu MHz (reads back %u)\n",
		    cf_dom[d].name, best, best_hz / 1000000ull, cf_rd(b, EPSS_PERF_STATE));
	}
	delay(20000);
	cf_probe("after");
	(void)thread_terminate(current_thread());
	thread_block(THREAD_CONTINUE_NULL);
}

void
sweet_cpufreq_init(void)
{
	static bool started;
	unsigned mode = 1;
	thread_t thread;

	if (started) {
		return;
	}
	started = true;
	(void)PE_parse_boot_argn("sweetcpufreq", &mode, sizeof(mode));
	if (mode == 0) {
		printf("SWEET CPUFREQ: disabled (sweetcpufreq=0)\n");
		return;
	}
	if (kernel_thread_start(cf_thread, (void *)(uintptr_t)mode, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
#endif
