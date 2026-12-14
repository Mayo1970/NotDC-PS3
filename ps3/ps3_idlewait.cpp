// Rows JIT WAIT RULE (+ MMU) and JIT CRI IDLE: the JIT's side of dc/sh4/rec_v2/idle_wait.h, and the log.
#include <stdio.h>

#include "types.h"
#include "dc/mem/sh4_mem.h"
#include "dc/mem/sb.h"
#include "dc/sh4/sh4_fullmmu.h"
#include "dc/sh4/sh4_mmu_jit.h"
#include "dc/sh4/sh4_interpreter.h"
#include "dc/sh4/sh4_registers.h"
#include "dc/sh4/rec_v2/idle_wait.h"

extern u32 update_cnt;
extern "C" int get_jit_wait_rule_preset();
extern "C" int get_jit_wait_mmu_preset();

#define WAIT_RUNS  256     // update runs a skip takes at most, ~9 ms of emulated time
#define WAIT_LINES 24

static struct
{
	u32 run, used;             // UpdateSystem_gate calls seen; the one that used the proof last
	u32 tries, proofs, skips, slices, lines, discards;
	IwEnt ent[IW_SETS][2];
	IwProof proof;
	IwRun work;
	CriTurn cri;
	u32 cri_turns, cri_skips, cri_low;
} s_iw;

// Main RAM, sound RAM, and the system bus registers that are plain data. ISTNRM is read by a function without side
// effects. GD-ROM's registers (0x5F70xx), SPG_STATUS and the timers change on their own or by the read.
static int bus_kind(u32 a)
{
	if (a >> 29 == 7)
		return IW_NO;
	if ((a >> 26 & 7) == 3)
		return IW_RAM;
	if (a >> 26 & 7)
		return IW_NO;
	const u32 p = a & 0x01FFFFFF;
	if (p >= 0x00800000 && p < 0x01000000)
		return IW_DEV;
	if ((p & 3) || p < 0x005F6800 || p > 0x005F7CFF || (p & 0xFFFFFF00) == 0x005F7000)
		return IW_NO;
	return p == 0x005F6900 || (sb_regs[(p - 0x005F6800) >> 2].flags & REG_READ_DATA) ? IW_DEV : IW_NO;
}

static u32 bus_read(u32 a, u32 size)
{
	return size == 4 ? ReadMem32(a) : size == 2 ? (u32)ReadMem16(a) : (u32)ReadMem8(a);
}

static u16 bus_code(u32 a) { return ReadMem16(a); }
static const IwBus s_bus = { bus_kind, bus_read, bus_code, 0 };
// The MMU JIT (Windows CE): a proof keeps physical addresses, so a skip needs no translation.
static const IwBus s_bus_mmu = { bus_kind, bus_read, bus_code, jx_wait_phys };

// From the main loop after an update without an interrupt, with the GPRs in Sh4cntx and next_pc a block's start. In a
// loop that only waits, time goes on here to the next interrupt or change of its memory. Returns the last update's result.
extern "C" int wait_rule_poll()
{
	if (!(g_jit_mmu ? get_jit_wait_mmu_preset() : get_jit_wait_rule_preset()))
		return 0;
	const IwBus& bus = g_jit_mmu ? s_bus_mmu : s_bus;
	// A process switch, a changed page or an I-cache flush: the same pc can be other code.
	const u32 space = g_jit_mmu ? jmmu_dkey() ^ g_jdgen << 16 : 0;
	const u32 pc = next_pc, run = ++s_iw.run;
	IwEnt& e = iw_find(s_iw.ent, pc, run);
	IwProof& p = s_iw.proof;
	const bool known = p.ops && p.pc == pc && p.space == space && run - s_iw.used < 4096;	// an old proof may be another program's
	if (!known && !iw_candidate(e, pc, run))
		return 0;

	IwRegs g;
	for (u32 i = 0; i < 16; i++)
		g.gp[i] = r[i];
	g.t = sr.T;
	g.p_r = pr;
	g.m_h = mach;
	g.m_l = macl;
	g.g_b = gbr;
	g.s_r = sr.status & 0x700083F2;
	if (!known || memcmp(&p.regs, &g, sizeof(g)) || !iw_memory_same(p, bus))
	{
		if (known && !iw_candidate(e, pc, run))
			return 0;
		s_iw.tries++;
		if (!iw_prove(s_iw.work, p, g, pc, bus))
		{
			s_iw.discards += iw_failed(e, run);
			return 0;
		}
		p.space = space;
		e.fails = 0;
		e.good = 1;
		s_iw.proofs++;
		if (s_iw.lines < WAIT_LINES)
		{
			s_iw.lines++;
			const IwSeen& a = p.seen[0], &b = p.seen[p.seen_n > 1 ? 1 : 0], &c = p.seen[p.seen_n > 2 ? 2 : 0];
			printf("[waitrule] %08X waits: %u ops, %u words read: %08X=%08X %08X=%08X %08X=%08X\n", pc, p.ops, p.seen_n,
			       a.addr, a.val, b.addr, b.val, c.addr, c.val);
		}
	}
	s_iw.used = run;
	s_iw.skips++;
	int rv = 0;
	for (u32 i = 0; i < WAIT_RUNS && !rv; i++)
	{
		const s32 n = Sh4cntx.sys_due > 1 ? Sh4cntx.sys_due : 1;
		Sh4cntx.sys_elapsed += n;
		s_iw.slices += n;
		rv = UpdateSystem_gate();
		if (!iw_memory_same(p, bus))
			break;
	}
	return rv;
}

// At the head of the CRI idle thread's loop: the cycles left in the slice, less the slices an idle turn skips.
extern "C" s32 cri_idle_turn(s32 cycles)
{
	const s32 slice = sh4_GetCpuTimeslice();
	const u32 now = (update_cnt + (u32)Sh4cntx.sys_elapsed) * (u32)slice - (u32)cycles;
	const u32 skip = cri_turn(s_iw.cri, now, (u32)slice);
	s_iw.cri_turns++;
	if (!skip)
		return cycles;
	s_iw.cri_skips++;
	s_iw.cri_low = s_iw.cri.low;
	return cycles - (s32)skip * slice;
}

// With each code cache clear: the next program can have other code at the same pc.
extern "C" void idle_wait_reset()
{
	memset(s_iw.ent, 0, sizeof(s_iw.ent));
	s_iw.proof.ops = 0;
}

// After each interrupt, with that row: it dropped the rest of a skip, and its time is not the thread's.
extern "C" void cri_idle_interrupt() { s_iw.cri.valid = 0; }

extern "C" void idle_wait_dump(double seconds)
{
	if (s_iw.tries)
		printf("[waitrule] proofs/s %.0f of %.0f tries | skips/s %.0f slices/s %.0f | discards/s %.0f\n", s_iw.proofs / seconds,
		       s_iw.tries / seconds, s_iw.skips / seconds, s_iw.slices / seconds, s_iw.discards / seconds);
	if (s_iw.cri_turns)
		printf("[criidle] turns/s %.0f skips/s %.0f | idle turn %u cycles\n", s_iw.cri_turns / seconds,
		       s_iw.cri_skips / seconds, s_iw.cri_low);
	s_iw.discards = s_iw.tries = s_iw.proofs = s_iw.skips = s_iw.slices = s_iw.cri_turns = s_iw.cri_skips = 0;
}
