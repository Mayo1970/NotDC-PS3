// Row JIT NL DIFFUSE: the JIT's side of ps3_jit_ndloop.h, and its log.
#include <stdio.h>
#include <string.h>

#include "types.h"
#include "dc/mem/sh4_mem.h"
#include "dc/sh4/sh4_registers.h"
#include "ps3_jit_ndloop.h"

u32* ps3ta_run_begin(u32 dest, u32* room);
void ps3ta_run_end(u32 n);
extern "C" int get_jit_nl_diffuse_preset();
extern u8 sq_both[64];

static struct
{
	u32 pc;                    // the function found last
	u32 calls, verts, none, notta;
	double all;                // vertices since boot
} s_nd;

static u16 nd_code(u32 a) { return ReadMem16(a); }

// ND_DONE, or which head of the loop the block at pc is; done: the pc where the JIT goes on after the last vertex.
extern "C" u32 nd_loop_match(u32 pc, u32* done)
{
	if (!get_jit_nl_diffuse_preset() || ((pc >> 24) & 0x1C) != 0x0C || (pc & 0x00FFFFFFu) < ND_B_OFS ||
	    (pc & 0x00FFFFFFu) > 0x00FFFE00u || ReadMem16(pc) != 0x6046)
		return ND_DONE;
	u32 at = ND_A;
	if (nl_hash(pc - ND_A_OFS, nd_code, 0, ND_LEN) != ND_HASH)
	{
		at = ND_B;
		if (nl_hash(pc - ND_B_OFS, nd_code, 0, ND_LEN) != ND_HASH)
			return ND_DONE;
	}
	if (s_nd.pc != pc - nd_ofs(at))
		printf("[ndloop] found at %08X: native\n", pc - nd_ofs(at));
	s_nd.pc = pc - nd_ofs(at);
	*done = s_nd.pc + ND_END_OFS;
	return at;
}

// From the JIT at a head, with the SH4 state in Sh4cntx. Returns 0 (nothing ran, the state is as it was), or the cycles
// used << 2 with 1: next_pc is in Sh4cntx, 2: at the loop's end, 3: at this head again.
extern "C" u32 nd_loop_call(u32 cycles, u32 pc, u32 head)
{
	NdRun rv = { 0, head, 0, 0 };
	if (fpscr.SZ && !fpscr.PR && (s32)cycles >= 0)
	{
		u32 room;
		u32* const out = ps3ta_run_begin(r[6] - 32, &room);
		if (out)
		{
			NlState s = { &xf[0], &fr[0], &r[0], (u32*)&sr.T, &fpul };
			rv = nd_run(s, &mem_b[0], out, room, (s32)cycles, (u32*)sq_both, head);
		}
		else
			s_nd.notta++;
	}
	if (!rv.v)
	{
		s_nd.none++;
		return 0;
	}
	if (rv.n)
		ps3ta_run_end(rv.n);
	Sh4cntx.jit_idle_work = 1;
	s_nd.calls++;
	s_nd.verts += rv.v;
	if (rv.at == ND_DONE)
		return rv.cycles << 2 | 2;
	next_pc = pc - nd_ofs(head) + nd_ofs(rv.at);
	return rv.cycles << 2 | (rv.at == head ? 3 : 1);
}

extern "C" void nd_loop_dump(double seconds)
{
	if (!s_nd.pc)
		return;
	s_nd.all += s_nd.verts;
	printf("[ndloop] %08X vertices/s %.0f calls/s %.0f | left to the JIT/s %.0f not TA/s %.0f | total %.0f\n", s_nd.pc,
	       s_nd.verts / seconds, s_nd.calls / seconds, s_nd.none / seconds, s_nd.notta / seconds, s_nd.all);
	s_nd.calls = s_nd.verts = s_nd.none = s_nd.notta = 0;
}
