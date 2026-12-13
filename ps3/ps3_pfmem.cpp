// Row JIT Fastmem PAGE FAULT (ps3_pfmem.h). The system calls and the flags are the ones ps3_fmprobe.cpp proved on
// hardware; syscalls 327 and 58 have no PSL1GHT name.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ppu-types.h>
#include <ppu-lv2.h>
#include <sys/memory.h>
#include <sys/thread.h>
#include <sys/event_queue.h>

#include "ps3_pfmem.h"
#include "ps3_pfmem_tab.h"
#include "ps3_jitmem.h"

#define PF_RAM_AT 0x0C000000u
#define PF_PRIO   500            // above the SH4 and render threads: a fault stops the SH4 thread until it runs
#define PF_CTX_PC 36             // the context: 32 GPRs, cr, pad, xer, lr, ctr, pc

static struct
{
	u32 win;
	sys_event_queue_t queue;
	sys_mem_id_t mem;
	sys_ppu_thread_t tid;
	PfTab* tab;
	u32 views;                  // mirrors mapped
	volatile u32 faults;
	bool have_queue, have_mem, have_thread;
	u64 ctx[64];
} s_pf;

// 1 MB pages for PPU and SPU threads. The larger window also takes the faults of a displacement that runs past the
// first 512 MB (base 0xFFFFFFF8 + 8).
struct PfWin { u32 size, flags, align; };
static const PfWin k_win[] =
{
	{ 0x30000000, 0x1040A, 0x20000000 },
	{ 0x20000000, 0x1040A, 0x20000000 },
	{ 0x20000000, 0x1040A, 0x10000000 },
};

static s32 pf_notify(u32 start, sys_event_queue_t queue)
{
	lv2syscall2(327, start, queue);
	return_to_user_prog(s32);
}

static s32 pf_context(u32 tid, void* ctx)
{
	lv2syscall2(58, tid, (u64)(uintptr_t)ctx);
	return_to_user_prog(s32);
}

static void pf_handler(void*)
{
	sys_event_t ev;
	while (sysEventQueueReceive(s_pf.queue, &ev, 0) == 0)
	{
		const u32 tid = (u32)ev.data_2;
		const s32 rc = pf_context(tid, s_pf.ctx);
		const u32 pc = (u32)s_pf.ctx[PF_CTX_PC];
		const u32* const at = rc == 0 ? pf_find(*s_pf.tab, pc, 0) : 0;
		if (!at)
		{
			// Not a JIT access: a bug, as C code only uses the RAM pointer. The thread stays stopped.
			printf("[pfmem] FAULT outside the JIT's accesses: address %08X pc %08X lr %08X thread %08X rc=%08X\n",
			       (unsigned)ev.data_1, (unsigned)pc, (unsigned)s_pf.ctx[34], (unsigned)tid, (unsigned)rc);
			continue;
		}
		u32* const site = (u32*)(uintptr_t)pc;
		*site = 0x48000000u | ((u32)((const u8*)(at + 2) - (const u8*)site) & 0x03FFFFFCu);
		ps3_jit_icache_sync(site, 4);
		pf_learn(*s_pf.tab, at[1]);
		s_pf.faults++;
		const s32 rr = sysThreadRecoverPageFault(tid);
		if (rr != 0)
			printf("[pfmem] resume rc=%08X pc %08X\n", (unsigned)rr, (unsigned)pc);
	}
	sysThreadExit(0);
}

static bool pf_open_window(const PfWin& w)
{
	sys_mem_addr_t at = 0;
	const s32 ra = sysMMapperAllocateAddress(w.size, w.flags, w.align, &at);
	const u32 win = (u32)at;
	// The JIT keeps the window in an address's top 3 bits, and one addis must build it: 512 MB aligned, below 2 GB.
	const bool fits = ra == 0 && !(win & (PF_WINDOW - 1)) && win < 0x80000000u;
	const s32 rn = fits ? pf_notify(win, s_pf.queue) : -1;
	printf("[pfmem] window %u MB: rc=%08X at %08X, page faults rc=%08X\n", (unsigned)(w.size >> 20), (unsigned)ra,
	       (unsigned)win, (unsigned)rn);
	if (rn == 0)
	{
		s_pf.win = win;
		return true;
	}
	if (ra == 0)
		sysMMapperFreeAddress(win);
	return false;
}

bool ps3_pfmem_open()
{
	if (s_pf.win)
		return true;
	s_pf.tab = (PfTab*)calloc(1, sizeof(PfTab));
	sys_event_queue_attr_t attr;
	memset(&attr, 0, sizeof(attr));
	attr.attr_protocol = SYS_EVENT_QUEUE_PRIO;
	attr.type = SYS_EVENT_QUEUE_PPU;
	memcpy(attr.name, "pfmem", 6);
	s_pf.have_queue = sysEventQueueCreate(&s_pf.queue, &attr, SYS_EVENT_QUEUE_KEY_LOCAL, 16) == 0;
	for (u32 k = 0; s_pf.tab && s_pf.have_queue && !s_pf.win && k < sizeof(k_win) / sizeof(k_win[0]); k++)
		pf_open_window(k_win[k]);
	if (!s_pf.win)
		ps3_pfmem_release();
	return s_pf.win != 0;
}

bool ps3_pfmem_reserve(u32 size, u8** ram)
{
	s32 rm = -1, rt = -1;
	if (ps3_pfmem_open())
	{
		rm = sysMMapperAllocateMemory(size, SYS_MEMORY_PAGE_SIZE_1M, &s_pf.mem);
		s_pf.have_mem = rm == 0;
	}
	while (s_pf.have_mem && s_pf.views < 4 && rm == 0)
	{
		rm = sysMMapperMapMemory(s_pf.win + PF_RAM_AT + s_pf.views * size, s_pf.mem, SYS_MEMORY_PROT_READ_WRITE);
		s_pf.views += rm == 0;
	}
	if (s_pf.views == 4)
	{
		rt = sysThreadCreate(&s_pf.tid, pf_handler, NULL, PF_PRIO, 0x8000, THREAD_JOINABLE, (char*)"notdc_pfmem");
		s_pf.have_thread = rt == 0;
	}
	if (!s_pf.have_thread)
	{
		printf("[pfmem] OFF, JIT Fastmem ON instead: window %08X, memory rc=%08X, %u views, thread rc=%08X\n",
		       (unsigned)s_pf.win, (unsigned)rm, (unsigned)s_pf.views, (unsigned)rt);
		ps3_pfmem_release();
		return false;
	}
	*ram = (u8*)(uintptr_t)(s_pf.win + PF_RAM_AT);
	memset(*ram, 0, size);
	printf("[pfmem] ON: window %08X, RAM %08X\n", (unsigned)s_pf.win, (unsigned)(s_pf.win + PF_RAM_AT));
	return true;
}

void ps3_pfmem_release()
{
	// The handler's receive fails when the queue goes, which ends it.
	if (s_pf.have_queue)
		sysEventQueueDestroy(s_pf.queue, SYS_EVENT_QUEUE_FORCE_DESTROY);
	if (s_pf.have_thread)
	{
		u64 rv;
		sysThreadJoin(s_pf.tid, &rv);
	}
	for (u32 k = 0; k < s_pf.views; k++)
	{
		sys_mem_id_t id;
		sysMMapperUnmapMemory(s_pf.win + PF_RAM_AT + k * 0x01000000u, &id);
	}
	if (s_pf.have_mem)
		sysMMapperFreeMemory(s_pf.mem);
	if (s_pf.win)
		sysMMapperFreeAddress(s_pf.win);
	free(s_pf.tab);
	memset(&s_pf, 0, sizeof(s_pf));
}

u32 ps3_pfmem_window() { return s_pf.win; }
bool ps3_pfmem_room() { return pf_room(*s_pf.tab); }
bool ps3_pfmem_known(u32 key) { return pf_known(*s_pf.tab, key); }

void ps3_pfmem_block(const void* hot, const u32* cold, const u32* end)
{
	pf_block(*s_pf.tab, (u32)(uintptr_t)hot, (u32)(uintptr_t)cold, (u32)(uintptr_t)end);
}

void ps3_pfmem_clear()
{
	if (s_pf.tab)
		s_pf.tab->stale = true;
}

void ps3_pfmem_stats(u32* faults, u32* learned)
{
	*faults = s_pf.faults;
	*learned = s_pf.tab ? s_pf.tab->learned : 0;
}
