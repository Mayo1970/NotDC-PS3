// Row JIT D3D LOOPS: the JIT's side of ps3_jit_ddloop.h (MMU JIT, Windows CE), and its log.
#include <stdio.h>
#include <string.h>

#include "types.h"
#include "dc/mem/sh4_mem.h"
#include "dc/sh4/sh4_fullmmu.h"
#include "dc/sh4/sh4_mmu_jit.h"
#include "dc/sh4/sh4_registers.h"
#include "ps3_jit_ddloop.h"

extern "C" int get_jit_dd_loop_preset();
extern u8 sq_both[64];
u32* ps3ta_run_at(u32 pa, u32* room);
void ps3ta_run_end(u32 n);

#define DD_ROOM 256   // records a call flushes at most

static struct
{
	u32 out[DD_ROOM * 8];      // a call's records when they go neither to main RAM nor straight into the TA stream
	u32 calls, verts, none, ta, other, pa, ccalls, cverts, cnone;
	double all, call;          // vertices since boot: the draw's, the clip test's
	u32 found[2];
} s_dd __attribute__((aligned(128)));

static u32 s_dd_delta;       // physical - virtual pc of the code dd_code reads
static u16 dd_code(u32 a) { return ReadMem16(a + s_dd_delta); }

static inline u32 dd_ofs(u32 head)
{
	return head == DD_START ? DD_START_OFS : head == DD_EVEN ? DD_EVEN_OFS : head == DD_ODD ? DD_ODD_OFS : DD_CLIP_OFS;
}

// DD_DONE, or which head of the two loops the block at pc is; done: the pc after the loop. delta: physical - virtual pc.
extern "C" u32 dd_loop_match(u32 pc, u32 delta, u32* done)
{
	const u32 pa = pc + delta;
	if (!get_jit_dd_loop_preset() || !g_mmu_fast || ((pa >> 26) & 7) != 3 || (pa >> 29) == 7)
		return DD_DONE;
	const u16 op = ReadMem16(pa);
	if (op != 0xE005 && op != 0x6DB5 && op != 0xF049)
		return DD_DONE;
	s_dd_delta = delta;
	for (u32 head = op == 0xE005 ? DD_START : op == 0x6DB5 ? DD_EVEN : DD_CLIP; head <= DD_CLIP; head++)
	{
		const bool clip = head == DD_CLIP;
		const u32 ofs = dd_ofs(head), len = clip ? DD_CLIP_LEN : DD_DRAW_LEN, p = pc & 0x3FF;
		// The translation of the block's 1 KB page holds for the loop only inside that page.
		if (p < ofs || p - ofs + len > 0x400 || nl_hash(pc, dd_code, ofs, len) != (clip ? DD_CLIP_HASH : DD_DRAW_HASH))
			continue;
		if (s_dd.found[clip] != pc - ofs)
			printf("[ddloop] %s at %08X: native\n", clip ? "clip test" : "draw", pc - ofs);
		s_dd.found[clip] = pc - ofs;
		*done = pc - ofs + len;
		return head;
	}
	return DD_DONE;
}

// Where the records from store queue address dest on go: the physical address, and how many of them in one piece.
static u32 dd_target(u32 dest, u32 want, u32* room)
{
	const u32 pa = jx_sq_phys(dest);
	if (pa == 0xFFFFFFFF)
		return pa;
	if (want > DD_ROOM)
		want = DD_ROOM;
	// 1 KB is the smallest page. mem_b repeats every 16 MB.
	u32 n = (0x400 - (dest & 0x3FF)) >> 5;
	while (n < want && jx_sq_phys(dest + n * 32) == pa + n * 32 && ((pa + n * 32) ^ pa) < 0x01000000)
		n += 32;
	*room = n < want ? n : want;
	return pa;
}

static u32 dd_draw(NlState& s, const DdMem& mem, u32 head, s32 cycles, DdRun* rv)
{
	const u32 dest = r[14] + (head == DD_START ? 32 : 0);
	if (!fpscr.SZ || (dest & 31) || (dest >> 26) != 0x38 || cycles < 0)
		return 0;
	u32 room;
	// A vertex takes 6 cycles or more.
	const u32 pa = dd_target(dest, (u32)cycles / 6 + 8, &room);
	if (pa == 0xFFFFFFFF)
		return 0;
	const bool ram = ((pa >> 26) & 7) == 3;
	u32 fit = 0;
	u32* const ta = ram ? 0 : ps3ta_run_at(pa, &fit);
	if (ta && fit < room)
		room = fit;
	*rv = dd_draw_run(s, mem, head, ram ? (u32*)&mem_b[pa & 0x00FFFFFF] : ta ? ta : s_dd.out, room, ta != 0, cycles,
	                  (u32*)sq_both);
	if (!rv->n || ram)
		return rv->n;
	if (ta)
	{
		ps3ta_run_end(rv->flushed);
		s_dd.ta += rv->flushed;
		return rv->n;
	}
	// Any other target: each record through the store queue, as the SH4 code's pref.
	u32 last[16];
	memcpy(last, sq_both, 64);
	for (u32 i = 0; i < rv->flushed; i++)
	{
		memcpy(&sq_both[(dest + i * 32) & 0x20], &s_dd.out[i * 8], 32);
		jx_pref(dest + i * 32);
	}
	memcpy(sq_both, last, 64);
	s_dd.other += rv->flushed;
	s_dd.pa = pa;
	return rv->n;
}

// From the JIT at a head, with the SH4 state in Sh4cntx. Returns 0 (nothing ran, the state is as it was), or the cycles
// used << 2 with 1: next_pc is in Sh4cntx, 2: at the loop's end, 3: at this head again.
extern "C" u32 dd_loop_call(u32 cycles, u32 pc, u32 head)
{
	const bool clip = head == DD_CLIP;
	DdRun rv = { 0, 0, 0, 0 };
	// SR.FD: the block raises the exception.
	if (!sr.FD && !fpscr.PR)
	{
		const DdMem mem = { jmmu_table(sr.MD ? 2 : 0), jmmu_table_size() - 1, jmmu_page };
		NlState s = { &xf[0], &fr[0], &r[0], (u32*)&sr.T, &fpul };
		if (!clip)
			dd_draw(s, mem, head, (s32)cycles, &rv);
		else if (!fpscr.SZ)
			rv = dd_clip_run(s, mem, (s32)cycles);
	}
	if (!rv.n)
	{
		(clip ? s_dd.cnone : s_dd.none)++;
		return 0;
	}
	Sh4cntx.jit_idle_work = 1;
	(clip ? s_dd.ccalls : s_dd.calls)++;
	(clip ? s_dd.cverts : s_dd.verts) += rv.n;
	if (rv.at == DD_DONE)
		return rv.cycles << 2 | 2;
	next_pc = pc - dd_ofs(head) + dd_ofs(rv.at);
	return rv.cycles << 2 | (rv.at == head ? 3 : 1);
}

extern "C" void dd_loop_dump(double seconds)
{
	if (!s_dd.found[0] && !s_dd.found[1])
		return;
	s_dd.all += s_dd.verts;
	s_dd.call += s_dd.cverts;
	printf("[ddloop] draw vertices/s %.0f calls/s %.0f left to the JIT/s %.0f TA/s %.0f slow/s %.0f (%08X) | clip vertices/s %.0f"
	       " calls/s %.0f left/s %.0f | total %.0f %.0f\n", s_dd.verts / seconds, s_dd.calls / seconds, s_dd.none / seconds,
	       s_dd.ta / seconds, s_dd.other / seconds, s_dd.pa, s_dd.cverts / seconds, s_dd.ccalls / seconds, s_dd.cnone / seconds, s_dd.all,
	       s_dd.call);
	s_dd.calls = s_dd.verts = s_dd.none = s_dd.ta = s_dd.other = s_dd.ccalls = s_dd.cverts = s_dd.cnone = 0;
}
