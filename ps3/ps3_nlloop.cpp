// Rows JIT NL LOOP, JIT NL LOOP 0.8: the JIT's side of ps3_jit_nlloop.h and ps3_jit_nlloop08.h, and their log.
#include <stdio.h>
#include <string.h>

#include "types.h"
#include "dc/mem/sh4_mem.h"
#include "dc/sh4/sh4_registers.h"
#include "ps3_jit_nlloop.h"
#include "ps3_jit_nlloop08.h"

u32* ps3ta_run_begin(u32 dest, u32* room);
void ps3ta_run_end(u32 n);
extern "C" int get_jit_nl_loop_preset();
extern "C" int get_jit_nl_loop08_preset();
extern u8 sq_both[64];

static struct
{
	u32 pc, w0, w1;            // the loop found last, and two words of its code
	u32 done;                  // its rts, from the head: NL_DONE or NL08_DONE
	u32 calls, verts, none, notta;
	double all;                // vertices since boot
} s_nl;

static inline u32 code_word(u32 a) { return *(const u32*)&mem_b[a & 0x00FFFFFCu]; }
static u16 code_half(u32 a) { return ReadMem16(a); }
static u32 table_read(u32 a) { return ReadMem32(a); }

// 0, or the offset of the loop's rts when the block at pc is the head of a loop whose row is ON. The address and the
// game do not matter, only the code does.
extern "C" u32 nl_loop_match(u32 pc)
{
	if (((pc >> 24) & 0x1C) != 0x0C || (pc & 0x00FFFFFFu) < NL_BACK || (pc & 0x00FFFFFFu) > 0x00FFFE00u ||
	    ReadMem16(pc) != 0xF6E9)
		return 0;
	const u32 done = get_jit_nl_loop_preset() && nl_hash(pc, code_half) == NL_HASH ? NL_DONE :
	                 get_jit_nl_loop08_preset() && nl_hash(pc, code_half, NL08_BACK, NL08_LEN) == NL08_HASH ? NL08_DONE : 0;
	if (!done)
		return 0;
	if (s_nl.pc != pc)
		printf("[nlloop] found at %08X: native, library 0.%u\n", pc, done == NL_DONE ? 9 : 8);
	s_nl.pc = pc;
	s_nl.done = done;
	s_nl.w0 = code_word(pc);
	s_nl.w1 = code_word(pc + done);
	return done;
}

// From the JIT at the loop's head, with the SH4 state in Sh4cntx. Returns nl_run's result; 0 leaves the state as it was.
extern "C" u32 nl_loop_call(u32 cycles, u32 pc)
{
	// Code written over the loop without an I-cache flush; another copy of the loop is looked up again.
	if ((pc != s_nl.pc || code_word(pc) != s_nl.w0 || code_word(pc + s_nl.done) != s_nl.w1) && !nl_loop_match(pc))
		return NL_NONE;
	if (!fpscr.SZ || fpscr.PR)
		return NL_NONE;
	u32 room, n;
	u32* const out = ps3ta_run_begin(r[6] + 32, &room);
	if (!out)
	{
		s_nl.notta++;
		return NL_NONE;
	}
	NlState s = { &xf[0], &fr[0], &r[0], (u32*)&sr.T, &fpul };
	const u32 rv = s_nl.done == NL_DONE ? nl_run(s, &mem_b[0], out, room, (s32)cycles, (u32*)sq_both, table_read, &n) :
	                                      nl08_run(s, &mem_b[0], out, room, (s32)cycles, (u32*)sq_both, &n);
	if (!n)
	{
		s_nl.none++;
		return NL_NONE;
	}
	ps3ta_run_end(n);
	Sh4cntx.jit_idle_work = 1;
	s_nl.calls++;
	s_nl.verts += n;
	return rv;
}

extern "C" void nl_loop_dump(double seconds)
{
	if (!s_nl.pc)
		return;
	s_nl.all += s_nl.verts;
	printf("[nlloop] %08X vertices/s %.0f calls/s %.0f | left to the JIT/s %.0f not TA/s %.0f | total %.0f\n", s_nl.pc,
	       s_nl.verts / seconds, s_nl.calls / seconds, s_nl.none / seconds, s_nl.notta / seconds, s_nl.all);
	s_nl.calls = s_nl.verts = s_nl.none = s_nl.notta = 0;
}
