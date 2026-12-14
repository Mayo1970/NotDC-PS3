#pragma once
// Row JIT TIMER SKIP: the 32-bit read stub that ends the timeslice in a timer wait. Needs ppc_emitter.h, ppc_call and
// ppc_jump in scope; misc/tpoll_check runs it on a PPC64 model.

#define TP_PAGE 0x1FD8u   // bits 28-16 of a TMU register's address (0xFFD8.... and 0x1FD8....)
#define TP_HIST 4u        // a wait loop may read the timer at up to 4 places in a turn
#define TP_TURN 12u       // one whole turn: a read that repeats the hash of k reads ago counts as 12 / k
#define TP_SNAP 19u       // timer value, call site, r11, PR, the 15 pinned GPRs
#define TP_FAILS 32u      // reads in a row with no proof of a wait, before a pause
#define TP_PAUSE 512u     // reads a pause lets pass with no check: a game that works between its reads pays little

// 128-byte aligned, so every field stays in the 16-bit reach.
struct TpState { u32 site, same, reads, skips, hash[TP_HIST], snap[TP_SNAP], fails, pause, pauses; };

// ctx, cyc, the pinned SH4 GPRs; r11 and PR are context words.
struct TpRegs { u32 ctx, cyc, pin_first, pin_count, r11_ofs, pr_ofs; };

// Stands in for read32 (r3 = address, result in r3). After one turn of equal hashes the state is saved; one turn later
// an exact match with it proves a wait (a hash alone can miss a counter and a pointer that step together). Then cyc
// becomes 0, so the next poll ends the timeslice.
static inline void emit_tpoll_stub(const TpRegs& g, const TpState* st, void* read32)
{
	const u32 a = (u32)(uintptr_t)st;
	const s32 lo = (s16)(a & 0xFFFF);
	const u32 hi = (a - (u32)lo) >> 16;
	const u32 t = 4, site = 5, base = 6, h = 8, diff = 10, w = 12;
	const u32 old[TP_HIST] = { 7, 9, 10, 12 };
	// A state word's register; r11 and PR are loaded into old[0] and old[1] first.
	const u32 v0[4] = { 3, site, old[0], old[1] };
	#define TP_WORD(k) ((k) < 4 ? v0[k] : g.pin_first + (k) - 4)
	#define TP_OFS(f) ((u32)(lo + (s32)offsetof(TpState, f)))

	ppc_rlwinmx(t, 3, 16, 19, 31, 0);
	ppc_cmpli(ppc_cr0, t, TP_PAGE, 0);
	ppc_label* tmu = ppc_CreateLabel();
	ppc_bcx(BO_TRUE, BI_CR0_EQ, 0, 0, 0);
	ppc_jump(read32);
	tmu->MarkLabel();
	ppc_addis(base, 0, hi);
	ppc_lwz(t, base, TP_OFS(pause));
	ppc_cmpi(ppc_cr0, t, 0, 0);
	ppc_label* check = ppc_CreateLabel();
	ppc_bcx(BO_TRUE, BI_CR0_EQ, 0, 0, 0);
	ppc_addi(t, t, -1);
	ppc_stw(t, base, TP_OFS(pause));
	ppc_jump(read32);
	check->MarkLabel();

	// The callee saves its LR in this frame's slot, so the site waits in the state.
	ppc_mflr(site);
	ppc_stw(site, base, TP_OFS(site));
	ppc_call(read32);
	ppc_addis(base, 0, hi);
	ppc_lwz(site, base, TP_OFS(site));
	ppc_mtlr(site);

	ppc_lwz(t, base, TP_OFS(fails));
	ppc_addi(t, t, 1);
	ppc_cmpli(ppc_cr0, t, TP_FAILS, 0);
	ppc_stw(t, base, TP_OFS(fails));
	ppc_label* go = ppc_CreateLabel();
	ppc_bcx(BO_FALSE, BI_CR0_GT, 0, 0, 0);
	ppc_lwz(h, base, TP_OFS(pauses));
	ppc_li(t, 0);
	ppc_li(w, TP_PAUSE);
	ppc_addi(h, h, 1);
	ppc_stw(t, base, TP_OFS(fails));
	ppc_stw(t, base, TP_OFS(same));
	ppc_stw(w, base, TP_OFS(pause));
	ppc_stw(h, base, TP_OFS(pauses));
	ppc_bclrx(BO_ALWAYS, BI_CR0_EQ, 0);
	go->MarkLabel();

	// Pinned GPRs carry junk high words: only low words are stored or compared.
	ppc_lwz(old[0], g.ctx, g.r11_ofs);
	ppc_lwz(old[1], g.ctx, g.pr_ofs);
	ppc_ori(h, 3, 0);
	for (u32 k = 1; k < g.pin_count + 4; k++)
	{
		ppc_rlwinmx(h, h, 5, 0, 31, 0);
		ppc_xorx(h, h, TP_WORD(k), 0);
	}

	ppc_lwz(t, base, TP_OFS(reads));
	for (u32 k = 0; k < TP_HIST; k++)
		ppc_lwz(old[k], base, TP_OFS(hash) + 4 * k);
	ppc_addi(t, t, 1);
	ppc_stw(t, base, TP_OFS(reads));
	ppc_stw(h, base, TP_OFS(hash));
	for (u32 k = 1; k < TP_HIST; k++)
		ppc_stw(old[k - 1], base, TP_OFS(hash) + 4 * k);

	ppc_label* same[TP_HIST];
	for (u32 k = 0; k < TP_HIST; k++)
	{
		ppc_li(t, TP_TURN / (k + 1));
		ppc_cmpl(ppc_cr0, old[k], h, 0);
		same[k] = ppc_CreateLabel();
		ppc_bcx(BO_TRUE, BI_CR0_EQ, 0, 0, 0);
	}
	ppc_li(t, 0);
	ppc_stw(t, base, TP_OFS(same));
	ppc_bclrx(BO_ALWAYS, BI_CR0_EQ, 0);

	for (u32 k = 0; k < TP_HIST; k++)
		same[k]->MarkLabel();
	ppc_lwz(h, base, TP_OFS(same));
	ppc_addx(t, h, t, 0, 0);
	ppc_stw(t, base, TP_OFS(same));
	ppc_cmpli(ppc_cr0, t, TP_TURN, 0);
	ppc_bltlr();
	ppc_lwz(old[0], g.ctx, g.r11_ofs);
	ppc_lwz(old[1], g.ctx, g.pr_ofs);
	ppc_cmpli(ppc_cr0, h, TP_TURN, 0);
	ppc_label* second = ppc_CreateLabel();
	ppc_bcx(BO_FALSE, BI_CR0_LT, 0, 0, 0);
	// The first whole turn ends here: save the state.
	for (u32 k = 0; k < g.pin_count + 4; k++)
		ppc_stw(TP_WORD(k), base, TP_OFS(snap) + 4 * k);
	ppc_bclrx(BO_ALWAYS, BI_CR0_EQ, 0);

	second->MarkLabel();
	ppc_li(diff, 0);
	for (u32 k = 0; k < g.pin_count + 4; k++)
	{
		ppc_lwz(w, base, TP_OFS(snap) + 4 * k);
		ppc_xorx(w, w, TP_WORD(k), 0);
		ppc_orx(diff, diff, w, 0);
	}
	ppc_cmpli(ppc_cr0, diff, 0, 0);
	ppc_bclrx(BO_FALSE, BI_CR0_EQ, 0);
	ppc_li(t, 0);
	ppc_stw(t, base, TP_OFS(fails));
	// Cycles already spent stay spent: only a count above 0 is cut.
	ppc_cmpi(ppc_cr0, g.cyc, 0, 0);
	ppc_bclrx(BO_FALSE, BI_CR0_GT, 0);
	ppc_li(g.cyc, 0);
	ppc_lwz(t, base, TP_OFS(skips));
	ppc_addi(t, t, 1);
	ppc_stw(t, base, TP_OFS(skips));
	ppc_bclrx(BO_ALWAYS, BI_CR0_EQ, 0);
	#undef TP_WORD
	#undef TP_OFS
}
