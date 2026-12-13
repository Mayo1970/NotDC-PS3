// Page-fault fastmem probe (ps3_fmprobe.h). Each test runs on its own thread, so one that never resumes
// leaves the boot alive: the test times out and the log says so.

#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>

#include <ppu-types.h>
#include <ppu-lv2.h>
#include <sys/memory.h>
#include <sys/thread.h>
#include <sys/event_queue.h>
#include <sys/file.h>

#include "ps3_fmprobe.h"
#include "ps3_jitmem.h"
#include "ps3_timebase.h"
#include "config/config.h"

#define FMP_LOG     "/dev_hdd0/data/NotDC/fmprobe.log"
#define FMP_MAGIC   0x1234u      // what a patched site returns, plus 1
#define FMP_MARK    0x5A5Au      // r8 at the fault: finds the GPRs in the context
#define FMP_MAPPED  0x00C0FFEEu  // what the handler writes after it maps the page
#define FMP_SPU_OK  0x10000u     // page-fault flag for a window that SPU threads can also reach (RPCS3's name: SPU_ALLOW)
#define FMP_RAM     0x01000000u
#define FMP_COST    64
#define FMP_SITES   (4 + FMP_COST)
#define FMP_WORDS   8
#define FMP_CTX     1024
#define FMP_WAIT_MS 3000

// Only .text executes (ps3_jitmem.cpp).
static u8 s_code[FMP_SITES * FMP_WORDS * 4] __attribute__((aligned(128), section(".text"), used));

enum { ACT_PATCH, ACT_MAP };

struct ppc_opd { u64 entry; u64 toc; u64 env; };

static struct
{
	s32 fd;
	u32 win;
	sys_event_queue_t queue;
	sys_mem_id_t map_id;
	volatile u32 quit;

	// The running test. The victim thread writes site before each call.
	volatile u32 done, gave_up;
	volatile u32 action, quiet, cap, faults;
	u32* volatile site;
	u32 first, count, addr;
	u64 value;
	volatile u64 ret;

	// The last fault, and its times.
	volatile u64 t_event, t_recover;
	s32 rc_ctx, rc_recover;
	u32 pc_ok;
	u64 ctx[FMP_CTX / 8];

	u64 us10_sum, us10_min, us10_max, in_sum, work_sum, out_sum;
	u32 cost_bad;
} s_p;

// The fsync keeps the lines before a console freeze.
static void fmp_log(const char* fmt, ...)
{
	char line[256];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1)
		n = sizeof(line) - 1;
	printf("[fmprobe] %s", line);
	if (s_p.fd < 0)
		return;
	u64 w;
	sysLv2FsWrite(s_p.fd, line, n, &w);
	sysLv2FsFsync(s_p.fd);
}

// The windows to try, best first. The kernel refused 1 MB + all rights (HW 2026-12-13, 80010002); GT5 uses the last.
struct FmpWin { u32 size, flags; };
static const FmpWin k_win[] =
{
	{ 0x20000000, 0x400 | 8 | 2 | FMP_SPU_OK },
	{ 0x20000000, 0x400 | 8 | 2 },
	{ 0x20000000, 0x400 | 8 },
	{ 0x20000000, 0x200 | 8 | 2 | FMP_SPU_OK },
	{ 0x20000000, 0x200 | 8 | 2 },
	{ 0x20000000, 0x200 | 8 },
	{ 0x20000000, 0x400 | 15 },
	{ 0x10000000, 0x200 | 8 | 2 | FMP_SPU_OK },
};

static s32 fmp_enable_notify(u32 start, sys_event_queue_t queue)
{
	lv2syscall2(327, start, queue);
	return_to_user_prog(s32);
}

static s32 fmp_get_context(u32 tid, void* ctx)
{
	lv2syscall2(58, tid, (u64)(uintptr_t)ctx);
	return_to_user_prog(s32);
}

static u32* fmp_site(u32 k) { return (u32*)(s_code + k * FMP_WORDS * 4); }

// fn(r3 = SH4 address, r4 = window, r5 = store data). Word 3 is the access in the form the JIT would emit.
static void fmp_emit(u32 k, u32 access)
{
	u32* c = fmp_site(k);
	c[0] = 0x38E00000;                 // li r7,0
	c[1] = 0x39000000 | FMP_MARK;      // li r8,FMP_MARK
	c[2] = 0x546600FE;                 // rlwinm r6,r3,0,3,31
	c[3] = access;
	c[4] = 0x38670001;                 // addi r3,r7,1
	c[5] = 0x4E800020;                 // blr
	c[6] = 0x38E00000 | FMP_MAGIC;     // slow path: li r7,FMP_MAGIC
	c[7] = 0x4BFFFFF4;                 // b c[4]
}

#define FMP_LWZX 0x7CE6202Eu   // lwzx r7,r6,r4
#define FMP_STWX 0x7CA6212Eu   // stwx r5,r6,r4
#define FMP_LFSX 0x7C26242Eu   // lfsx f1,r6,r4

static u64 fmp_call(u32 k, u32 addr, u64 value)
{
	u64 toc;
	__asm__ volatile("mr %0,2" : "=r"(toc));
	ppc_opd d;
	d.entry = (u64)(uintptr_t)fmp_site(k);
	d.toc = toc;
	d.env = 0;
	// The compiler cannot see that the call reads the descriptor.
	__asm__ volatile("" : : "r"(&d) : "memory");
	u64 (*fn)(u64, u64, u64) = (u64 (*)(u64, u64, u64))(void*)&d;
	return fn(addr, s_p.win, value);
}

// Where the kernel put the PC and the markers, in case the context differs from the expected layout
// (32 GPRs, cr, pad, xer, lr, ctr, pc).
static void fmp_log_context()
{
	const u64 site = (u64)(uintptr_t)s_p.site;
	const u8* b = (const u8*)s_p.ctx;
	int size = FMP_CTX;
	while (size > 0 && b[size - 1] == 0xAA)
		size--;
	s_p.pc_ok = s_p.rc_ctx == 0 && s_p.ctx[36] == site;
	fmp_log("  context rc=%08X bytes=%d pc=%016llX site=%08X r8=%llX r3=%llX\n", (unsigned)s_p.rc_ctx, size,
	        (unsigned long long)s_p.ctx[36], (unsigned)site, (unsigned long long)s_p.ctx[8],
	        (unsigned long long)s_p.ctx[3]);
	for (u32 k = 0; k + 4 <= FMP_CTX; k += 4)
	{
		u32 w;
		memcpy(&w, b + k, 4);
		if (w == (u32)site)
			fmp_log("  the site address is at context byte %u\n", k);
	}
}

static void fmp_handler(void*)
{
	while (!s_p.quit)
	{
		sys_event_t ev;
		if (sysEventQueueReceive(s_p.queue, &ev, 100 * 1000) != 0)
			continue;
		s_p.t_event = gettime();
		const u32 tid = (u32)ev.data_2;
		const u32 n = ++s_p.faults;

		memset(s_p.ctx, 0xAA, sizeof(s_p.ctx));
		s_p.rc_ctx = fmp_get_context(tid, s_p.ctx);
		if (!s_p.quiet)
		{
			fmp_log("  fault %u: source=%llX addr=%llX type|thread=%llX cause=%llX\n", (unsigned)n,
			        (unsigned long long)ev.source, (unsigned long long)ev.data_1,
			        (unsigned long long)ev.data_2, (unsigned long long)ev.data_3);
			if (n == 1)
				fmp_log_context();
		}
		// A site that faults again does not see the patch: leave the thread stopped.
		if (n > s_p.cap)
		{
			s_p.gave_up = 1;
			continue;
		}
		if (s_p.action == ACT_PATCH)
		{
			u32* site = s_p.site;
			*site = 0x4800000C;            // b slow path
			ps3_jit_icache_sync(site, 4);
		}
		else
		{
			const u32 at = (u32)ev.data_1 & 0xFFF00000u;
			const s32 rc = sysMMapperMapMemory(at, s_p.map_id, SYS_MEMORY_PROT_READ_WRITE);
			fmp_log("  map at %08X rc=%08X\n", (unsigned)at, (unsigned)rc);
			if (rc != 0)
			{
				s_p.gave_up = 1;
				continue;
			}
			*(volatile u32*)(uintptr_t)(u32)ev.data_1 = FMP_MAPPED;
			__sync_synchronize();
		}
		s_p.t_recover = gettime();
		s_p.rc_recover = sysThreadRecoverPageFault(tid);
		if (!s_p.quiet || s_p.rc_recover != 0)
			fmp_log("  recover rc=%08X\n", (unsigned)s_p.rc_recover);
	}
	sysThreadExit(0);
}

static void fmp_victim(void*)
{
	for (u32 k = 0; k < s_p.count; k++)
	{
		const u32 s = s_p.first + k;
		s_p.site = fmp_site(s) + 3;
		__sync_synchronize();
		const u32 before = s_p.faults;
		const u64 t0 = gettime();
		s_p.ret = fmp_call(s, s_p.addr + k * 4, s_p.value);
		const u64 t1 = gettime();
		__sync_synchronize();
		if (s_p.count == 1)
			break;
		// Tenths of a microsecond.
		const u64 us10 = ticks_to_nanosecs(t1 - t0) / 100;
		s_p.us10_sum += us10;
		if (us10 < s_p.us10_min)
			s_p.us10_min = us10;
		if (us10 > s_p.us10_max)
			s_p.us10_max = us10;
		s_p.in_sum += s_p.t_event - t0;
		s_p.work_sum += s_p.t_recover - s_p.t_event;
		s_p.out_sum += t1 - s_p.t_recover;
		if (s_p.faults != before + 1 || s_p.ret != FMP_MAGIC + 1)
			s_p.cost_bad++;
	}
	__sync_synchronize();
	s_p.done = 1;
	sysThreadExit(0);
}

// True when the victim ended. A victim that stays stopped is left behind.
static bool fmp_run(const char* name, u32 first, u32 count, u32 addr, u32 action)
{
	s_p.done = s_p.gave_up = s_p.faults = 0;
	s_p.first = first;
	s_p.count = count;
	s_p.addr = addr;
	s_p.action = action;
	s_p.quiet = count > 1;
	s_p.cap = count > 1 ? count * 2 : 3;
	s_p.ret = 0;
	s_p.pc_ok = 0;
	fmp_log("%s: SH4 address %08X, host %08X\n", name, (unsigned)addr, (unsigned)(s_p.win + (addr & 0x1FFFFFFF)));
	__sync_synchronize();

	sys_ppu_thread_t tid;
	const s32 rc = sysThreadCreate(&tid, fmp_victim, NULL, 1001, 0x4000, THREAD_JOINABLE, (char*)"fmp_victim");
	if (rc != 0)
	{
		fmp_log("%s: thread create rc=%08X\n", name, (unsigned)rc);
		return false;
	}
	for (u32 ms = 0; !s_p.done && !s_p.gave_up && ms < FMP_WAIT_MS; ms++)
		usleep(1000);
	if (!s_p.done)
	{
		fmp_log("%s: FAIL, the thread did not resume (%u faults%s)\n", name, (unsigned)s_p.faults,
		        s_p.gave_up ? ", stopped by the handler" : "");
		return false;
	}
	u64 rv;
	sysThreadJoin(tid, &rv);
	return true;
}

static bool fmp_run_patch(const char* name, u32 site, u32 addr, u32* pc_ok)
{
	const bool ended = fmp_run(name, site, 1, addr, ACT_PATCH);
	// The context is valid also when the thread did not resume.
	if (pc_ok)
		*pc_ok = s_p.pc_ok;
	if (!ended)
		return false;
	const bool ok = s_p.faults == 1 && s_p.ret == FMP_MAGIC + 1;
	fmp_log("%s: %s, returned %llX (want %X), %u faults\n", name, ok ? "PASS" : "FAIL",
	        (unsigned long long)s_p.ret, FMP_MAGIC + 1, (unsigned)s_p.faults);
	return ok;
}

// The 16 MB at the four area 3 mirrors. Returns how many views show the same memory.
static u32 fmp_map_ram(sys_mem_id_t id, u32* mapped)
{
	u32 same = 0;
	for (u32 k = 0; k < 4; k++)
	{
		const u32 at = s_p.win + 0x0C000000u + k * FMP_RAM;
		const s32 rc = sysMMapperMapMemory(at, id, SYS_MEMORY_PROT_READ_WRITE);
		fmp_log("  view %u at %08X rc=%08X\n", (unsigned)k, (unsigned)at, (unsigned)rc);
		if (rc == 0)
			*mapped |= 1u << k;
	}
	if (!(*mapped & 1))
		return 0;
	volatile u32* v0 = (volatile u32*)(uintptr_t)(s_p.win + 0x0C000000u);
	for (u32 k = 0; k < 4; k++)
	{
		if (!(*mapped & (1u << k)))
			continue;
		volatile u32* v = v0 + k * (FMP_RAM / 4);
		u32 bad = 0;
		// Both directions, one word in each 64 KB and the last word.
		for (u32 w = 0; w < FMP_RAM / 4; w += 0x10000 / 4 - (w == 0xFF0000 / 4))
		{
			v0[w] = 0xA5000000u + w + k;
			__sync_synchronize();
			bad += v[w] != 0xA5000000u + w + k;
			v[w] = 0x5A000000u + w + k;
			__sync_synchronize();
			bad += v0[w] != 0x5A000000u + w + k;
		}
		fmp_log("  view %u against view 0: %u bad words\n", (unsigned)k, (unsigned)bad);
		same += bad == 0;
	}
	return same;
}

// Allocates window k with its own event queue and registers it for page faults. True: both stay open.
static bool fmp_open(u32 k)
{
	sys_event_queue_attr_t attr;
	memset(&attr, 0, sizeof(attr));
	attr.attr_protocol = SYS_EVENT_QUEUE_PRIO;
	attr.type = SYS_EVENT_QUEUE_PPU;
	memcpy(attr.name, "fmprobe", 8);
	s_p.win = 0;
	const s32 ra = sysMMapperAllocateAddress(k_win[k].size, k_win[k].flags, 0x10000000, &s_p.win);
	if (ra != 0)
		s_p.win = 0;
	const s32 rq = sysEventQueueCreate(&s_p.queue, &attr, SYS_EVENT_QUEUE_KEY_LOCAL, 16);
	const s32 rn = ra == 0 && rq == 0 ? fmp_enable_notify(s_p.win, s_p.queue) : -1;
	fmp_log("window %u: %u MB flags %05X: address rc=%08X at %08X, queue rc=%08X, notification rc=%08X\n", (unsigned)k,
	        (unsigned)(k_win[k].size >> 20), (unsigned)k_win[k].flags, (unsigned)ra, (unsigned)s_p.win, (unsigned)rq,
	        (unsigned)rn);
	if (rn == 0)
		return true;
	if (rq == 0)
		sysEventQueueDestroy(s_p.queue, SYS_EVENT_QUEUE_FORCE_DESTROY);
	if (ra == 0)
		sysMMapperFreeAddress(s_p.win);
	s_p.win = 0;
	return false;
}

static s32 fmp_close()
{
	const s32 rq = sysEventQueueDestroy(s_p.queue, SYS_EVENT_QUEUE_FORCE_DESTROY);
	const s32 ra = sysMMapperFreeAddress(s_p.win);
	if (rq | ra)
		fmp_log("window close: queue rc=%08X, address rc=%08X\n", (unsigned)rq, (unsigned)ra);
	return rq | ra;
}

static void fmp_tests()
{
	u32 pc_ok = 0;
	const bool ctl = fmp_run("control (map the page, resume)", 0, 1, 0x08000000u, ACT_MAP);
	if (ctl)
		fmp_log("control: %s, returned %llX (want %X), %u faults\n",
		        s_p.faults == 1 && s_p.ret == FMP_MAPPED + 1 ? "PASS" : "FAIL",
		        (unsigned long long)s_p.ret, FMP_MAPPED + 1, (unsigned)s_p.faults);

	const bool load = fmp_run_patch("load", 1, 0xA05F8000u, &pc_ok);
	fmp_log("Q1 the context gives the PC: %s\n", pc_ok ? "PASS" : "FAIL");
	const bool store = load && fmp_run_patch("store", 2, 0xE0000000u, NULL);
	const bool flt = store && fmp_run_patch("float load", 3, 0xA4000000u, NULL);
	fmp_log("Q2 the patched instruction runs after the resume: load %s, store %s, float %s\n",
	        load ? "PASS" : "FAIL", store ? "PASS" : load ? "FAIL" : "not run", flt ? "PASS" : store ? "FAIL" : "not run");
	if (!flt)
		return;

	s_p.us10_min = ~0ULL;
	if (!fmp_run("cost", 4, FMP_COST, 0xA05F8000u, ACT_PATCH))
		return;
	const u32 n = FMP_COST;
	fmp_log("Q4 one fault: average %llu, min %llu, max %llu (0.1 us), %u sites, %u bad\n",
	        (unsigned long long)(s_p.us10_sum / n), (unsigned long long)s_p.us10_min,
	        (unsigned long long)s_p.us10_max, (unsigned)n, (unsigned)s_p.cost_bad);
	fmp_log("   average to the handler %llu, handler %llu, back to the thread %llu (0.1 us)\n",
	        (unsigned long long)(ticks_to_nanosecs(s_p.in_sum / n) / 100),
	        (unsigned long long)(ticks_to_nanosecs(s_p.work_sum / n) / 100),
	        (unsigned long long)(ticks_to_nanosecs(s_p.out_sum / n) / 100));
}

void ps3_fmprobe()
{
	if (cfgLoadInt("ps3", "fmprobe", 0) == 0)
		return;
	// First, so a freeze in a test does not come back at the next boot.
	cfgSaveInt("ps3", "fmprobe", 0);

	if (sysLv2FsOpen(FMP_LOG, SYS_O_WRONLY | SYS_O_CREAT | SYS_O_TRUNC, &s_p.fd, 0666, NULL, 0) != 0)
		s_p.fd = -1;
	fmp_log("start, code at %08X\n", (unsigned)(uintptr_t)s_code);

	for (u32 k = 0; k < FMP_SITES; k++)
		fmp_emit(k, k == 2 ? FMP_STWX : k == 3 ? FMP_LFSX : FMP_LWZX);
	ps3_jit_icache_sync(s_code, sizeof(s_code));

	sys_mem_id_t ram = 0;
	u32 mapped = 0, same, pick = ~0u;
	s32 rc;
	sys_ppu_thread_t handler = 0;
	bool have_ram = false, have_map = false, have_win = false, have_handler = false;

	// Every window is tried, for the log; the tests use the first one the kernel takes.
	for (u32 k = 0; k < sizeof(k_win) / sizeof(k_win[0]); k++)
		if (fmp_open(k))
		{
			fmp_close();
			if (pick == ~0u)
				pick = k;
		}
	if (pick == ~0u)
	{
		fmp_log("Q0 page-fault notification: FAIL, the kernel takes no window\n");
		goto end;
	}
	fmp_log("Q0 page-fault notification: PASS, the tests use window %u\n", (unsigned)pick);
	have_win = fmp_open(pick);
	if (!have_win)
		goto end;

	rc = sysMMapperAllocateMemory(FMP_RAM, SYS_MEMORY_PAGE_SIZE_1M, &ram);
	have_ram = rc == 0;
	fmp_log("16 MB memory rc=%08X\n", (unsigned)rc);
	same = have_ram ? fmp_map_ram(ram, &mapped) : 0;
	fmp_log("Q3 the same 16 MB at 4 addresses: %s (%u of 4 views)\n", same == 4 ? "PASS" : "FAIL", (unsigned)same);

	rc = sysMMapperAllocateMemory(0x100000, SYS_MEMORY_PAGE_SIZE_1M, &s_p.map_id);
	have_map = rc == 0;
	fmp_log("1 MB memory rc=%08X\n", (unsigned)rc);

	rc = sysThreadCreate(&handler, fmp_handler, NULL, 500, 0x4000, THREAD_JOINABLE, (char*)"fmp_handler");
	have_handler = rc == 0;
	fmp_log("handler thread rc=%08X\n", (unsigned)rc);
	if (have_handler)
		fmp_tests();

end:
	if (have_handler)
	{
		u64 rv;
		s_p.quit = 1;
		sysThreadJoin(handler, &rv);
	}
	// The game needs this memory back. An error here costs memory for this boot only.
	sys_mem_id_t id;
	s32 bad = 0;
	for (u32 k = 0; k < 4; k++)
		if (mapped & (1u << k))
			bad |= sysMMapperUnmapMemory(s_p.win + 0x0C000000u + k * FMP_RAM, &id);
	if (have_ram)
		bad |= sysMMapperFreeMemory(ram);
	if (have_map)
	{
		// Not mapped when the control test did not get that far.
		sysMMapperUnmapMemory(s_p.win + 0x08000000u, &id);
		bad |= sysMMapperFreeMemory(s_p.map_id);
	}
	if (have_win)
		bad |= fmp_close();
	fmp_log("end, cleanup %s (%08X)\n", bad ? "FAILED: restart NotDC before a game" : "ok", (unsigned)bad);
	if (s_p.fd >= 0)
		sysLv2FsClose(s_p.fd);
}
