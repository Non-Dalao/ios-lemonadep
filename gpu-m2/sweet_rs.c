#include <pexpert/arm64/board_config.h>

#if defined(ARM64_BOARD_CONFIG_SWEET) || defined(ARM64_BOARD_CONFIG_LEMONADEP)
#include <kern/misc_protos.h>
#include <kern/debug.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/kalloc.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <vm/vm_kern.h>
#include <arm/caches_internal.h>
#include <arm/pmap/pmap.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern kern_return_t thread_terminate(thread_t);
extern void sweet_rs_start(void);
extern void sweet_rs_thread_dispatch(uintptr_t id, uintptr_t arg);

void sweet_rs_init(void);
void sweet_rs_log(const char *msg);
void sweet_rs_panic(const char *msg) __abortlike;
uintptr_t sweet_rs_io_map(uint64_t pa, uint64_t size);
bool sweet_rs_boot_arg_u32(const char *name, uint32_t *out);
void sweet_rs_delay_us(uint32_t us);
void sweet_rs_sleep_ms(uint32_t ms);
bool sweet_rs_spawn(void (*fn)(uintptr_t), uintptr_t arg);
bool sweet_rs_spawn_id(uintptr_t id, uintptr_t arg);
uintptr_t sweet_rs_alloc_contig(uint64_t size, uint64_t *pa);
void sweet_rs_cache_clean(uintptr_t va, uint64_t size);
void sweet_rs_cache_flush(uintptr_t va, uint64_t size);
uintptr_t sweet_rs_kalloc(uint64_t size);
void sweet_rs_kfree(uintptr_t ptr, uint64_t size);
void sweet_sta_init(void);

static int sweet_rs_sleep_chan;

void
sweet_sta_init(void)
{
}

void
sweet_rs_log(const char *msg)
{
	printf("%s", msg);
}

void
sweet_rs_panic(const char *msg)
{
	panic("%s", msg);
}

uintptr_t
sweet_rs_io_map(uint64_t pa, uint64_t size)
{
	return ml_io_map((vm_offset_t)pa, (vm_size_t)size);
}

bool
sweet_rs_boot_arg_u32(const char *name, uint32_t *out)
{
	return PE_parse_boot_argn(name, out, sizeof(*out));
}

void
sweet_rs_delay_us(uint32_t us)
{
	delay(us);
}

void
sweet_rs_sleep_ms(uint32_t ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&sweet_rs_sleep_chan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

struct sweet_rs_job {
	uintptr_t id;
	uintptr_t arg;
};

static void
sweet_rs_thread(void *p, __unused wait_result_t wr)
{
	struct sweet_rs_job job = *(struct sweet_rs_job *)p;
	kfree_data(p, sizeof(job));
	sweet_rs_sleep_ms(3000);
	sweet_rs_thread_dispatch(job.id, job.arg);
	(void)thread_terminate(current_thread());
	thread_block(THREAD_CONTINUE_NULL);
}

bool
sweet_rs_spawn_id(uintptr_t id, uintptr_t arg)
{
	struct sweet_rs_job *job = kalloc_data(sizeof(*job), Z_WAITOK);
	thread_t thread;
	if (job == NULL) {
		return false;
	}
	job->id = id;
	job->arg = arg;
	if (kernel_thread_start(sweet_rs_thread, job, &thread) != KERN_SUCCESS) {
		kfree_data(job, sizeof(*job));
		return false;
	}
	thread_deallocate(thread);
	return true;
}

bool
sweet_rs_spawn(void (*fn)(uintptr_t), uintptr_t arg)
{
	(void)fn;
	(void)arg;
	return false;
}

uintptr_t
sweet_rs_alloc_contig(uint64_t size, uint64_t *pa)
{
	vm_offset_t va = 0;
	if (kmem_alloc_contig(kernel_map, &va, (vm_size_t)round_page(size), PAGE_MASK, 0, 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_NOPAGEWAIT, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return 0;
	}
	*pa = kvtophys(va);
	CleanPoC_DcacheRegion(va, (size_t)round_page(size));
	return (uintptr_t)va;
}

void
sweet_rs_cache_clean(uintptr_t va, uint64_t size)
{
	CleanPoC_DcacheRegion((vm_offset_t)va, (size_t)size);
}

void
sweet_rs_cache_flush(uintptr_t va, uint64_t size)
{
	FlushPoC_DcacheRegion((vm_offset_t)va, (size_t)size);
}

uintptr_t
sweet_rs_kalloc(uint64_t size)
{
	return (uintptr_t)kalloc_data((size_t)size, Z_WAITOK | Z_ZERO);
}

void
sweet_rs_kfree(uintptr_t ptr, uint64_t size)
{
	void *p = (void *)ptr;
	kfree_data(p, (size_t)size);
}

void
sweet_rs_init(void)
{
	static bool started;
	if (started) {
		return;
	}
	started = true;
	sweet_rs_start();
}
#endif
