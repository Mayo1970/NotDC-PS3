// Row JIT NINJA STRIP: the JIT's side of ps3_jit_nsloop.h, and its log.
#include <stdio.h>
#include <string.h>

#include "types.h"
#include "dc/mem/sh4_mem.h"
#include "dc/sh4/sh4_registers.h"
#include "ps3_jit_nsloop.h"

u32* ps3ta_run_begin64(u32 dest, u32* room);
void ps3ta_run_end(u32 n);
extern "C" int get_jit_ninja_strip_preset();
extern u8 sq_both[64];

static struct
{
	u32 pc;                    // the loop found last, from its strip head
	u32 calls, verts, none, notta;
	double all;                // vertices since boot
} s_ns;

static u16 ns_code(u32 a) { return ReadMem16(a); }

// NS_DONE, or which head of the loop the block at pc is; done: the pc after the loop. Only the code counts, not where.
extern "C" u32 ns_loop_match(u32 pc, u32* done)
{
	if (!get_jit_ninja_strip_preset() || ((pc >> 24) & 0x1C) != 0x0C || (pc & 0x00FFFFFFu) < NS_MID_OFS ||
	    (pc & 0x00FFFFFFu) > 0x00FFFE00u)
		return NS_DONE;
	const u16 op = ReadMem16(pc);
	const u32 at = op == 0x9087 ? NS_STRIP : op == 0x7718 ? NS_MID : NS_DONE;
	if (at == NS_DONE || nl_hash(pc - ns_ofs(at), ns_code, 0, NS_LEN) != NS_HASH)
		return NS_DONE;
	if (s_ns.pc != pc - ns_ofs(at))
		printf("[nsloop] found at %08X: native\n", pc - ns_ofs(at));
	s_ns.pc = pc - ns_ofs(at);
	*done = s_ns.pc + NS_LEN;
	return at;
}

// From the JIT at a head, with the SH4 state in Sh4cntx. Returns 0 (nothing ran, the state is as it was), or the cycles
// used << 2 with 1: next_pc is in Sh4cntx, 2: at the loop's end, 3: at this head again.
extern "C" u32 ns_loop_call(u32 cycles, u32 pc, u32 head)
{
	NsRun rv = { 0, head, 0 };
	if (fpscr.SZ && !fpscr.PR && (s32)cycles >= 0)
	{
		u32 room;
		u32* const out = ps3ta_run_begin64(r[7], &room);
		if (out)
		{
			NlState s = { &xf[0], &fr[0], &r[0], (u32*)&sr.T, &fpul };
			rv = ns_run(s, &mem_b[0], out, room, (s32)cycles, (u32*)sq_both, head);
		}
		else
			s_ns.notta++;
	}
	if (!rv.n)
	{
		s_ns.none++;
		return 0;
	}
	ps3ta_run_end(rv.n);
	Sh4cntx.jit_idle_work = 1;
	s_ns.calls++;
	s_ns.verts += rv.n / 2;
	if (rv.at == NS_DONE)
		return rv.cycles << 2 | 2;
	next_pc = pc - ns_ofs(head) + ns_ofs(rv.at);
	return rv.cycles << 2 | (rv.at == head ? 3 : 1);
}

extern "C" void ns_loop_dump(double seconds)
{
	if (!s_ns.pc)
		return;
	s_ns.all += s_ns.verts;
	printf("[nsloop] %08X vertices/s %.0f calls/s %.0f | left to the JIT/s %.0f not TA/s %.0f | total %.0f\n", s_ns.pc,
	       s_ns.verts / seconds, s_ns.calls / seconds, s_ns.none / seconds, s_ns.notta / seconds, s_ns.all);
	s_ns.calls = s_ns.verts = s_ns.none = s_ns.notta = 0;
}
