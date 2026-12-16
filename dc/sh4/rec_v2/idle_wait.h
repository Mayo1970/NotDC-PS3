#pragma once
// Row JIT WAIT RULE: proves that a loop only waits, by one turn on a copy of the SH4's state. Row JIT CRI IDLE: the
// CRI idle thread's loop and its turn length. Needs u8..s32; misc/waitrule_check tests it.
#include <string.h>

#define IW_MAX_OPS 400     // SH4 ops tried for one proof
#define IW_STORES  16
#define IW_READS   32
#define IW_SEEN    (IW_READS + IW_STORES)

// What a turn may touch at an address. A device read must change nothing, and its value may change only at an update.
enum { IW_NO, IW_RAM, IW_DEV };

struct IwBus
{
	int (*kind)(u32 addr);
	u32 (*read)(u32 addr, u32 size);
	u16 (*code)(u32 addr);     // addr is IW_RAM
	u32 (*phys)(u32 addr, u32 acc);	// row JIT WAIT RULE MMU: the other three take its result; 0 = no translation
};

// acc, as sh4_mmu_int.cpp's AC_R, AC_W, AC_I. An address without a translation is ~0, which kind() calls IW_NO.
enum { IW_ACC_R, IW_ACC_W, IW_ACC_I };

// FPU state, the banks and VBR are not here: an op that changes them ends the proof. The names keep clear of the
// register macros of sh4_registers.h.
struct IwRegs { u32 gp[16], t, p_r, m_h, m_l, g_b, s_r; };

struct IwSeen { u32 addr, mask, val, size; };

// The result: the state at pc and the memory that keeps the loop waiting.
struct IwProof
{
	IwRegs regs;
	u32 pc, ops, seen_n;       // ops 0: no proof
	u32 space;                 // the caller's: the translations it was made with
	IwSeen seen[IW_SEEN];
};

struct IwRun
{
	const IwBus* bus;
	IwRegs g;
	u32 pc, imask;             // imask: the lowest one of the turn
	u32 store_n, read_n;
	IwSeen store[IW_STORES], read[IW_READS];
	bool bad;
};

static inline u32 iw_ram_word(u32 a) { return 0x0C000000u | (a & 0x00FFFFFCu); }
static inline u32 iw_phys(const IwRun& w, u32 a, u32 acc) { return w.bus->phys ? w.bus->phys(a, acc) : a; }
static inline u32 iw_mask(u32 size) { return size == 4 ? 0xFFFFFFFFu : size == 2 ? 0xFFFFu : 0xFFu; }

static inline IwSeen* iw_stored(IwRun& w, u32 word)
{
	for (u32 i = 0; i < w.store_n; i++)
		if (w.store[i].addr == word)
			return &w.store[i];
	return 0;
}

static inline u32 iw_load(IwRun& w, u32 a, u32 size)
{
	a = iw_phys(w, a, IW_ACC_R);
	const int kind = (a & (size - 1)) ? IW_NO : w.bus->kind(a);
	if (kind == IW_NO)
	{
		w.bad = true;
		return 0;
	}
	u32 mask = iw_mask(size), own = 0;
	if (kind == IW_RAM)
	{
		const u32 sh = (a & 3) * 8;
		const IwSeen* s = iw_stored(w, iw_ram_word(a));
		if (s)
		{
			own = (s->val & s->mask) >> sh & mask;
			mask &= ~(s->mask >> sh);
			if (!mask)
				return own;
		}
	}
	const u32 v = w.bus->read(a, size) & mask;
	u32 i = 0;
	while (i < w.read_n && (w.read[i].addr != a || w.read[i].size != size || w.read[i].mask != mask))
		i++;
	if (i == IW_READS || (i < w.read_n && w.read[i].val != v))
	{
		w.bad = true;
		return 0;
	}
	if (i == w.read_n)
	{
		const IwSeen n = { a, mask, v, size };
		w.read[w.read_n++] = n;
	}
	return v | own;
}

static inline void iw_store(IwRun& w, u32 a, u32 v, u32 size)
{
	a = iw_phys(w, a, IW_ACC_W);
	if ((a & (size - 1)) || w.bus->kind(a) != IW_RAM)
	{
		w.bad = true;
		return;
	}
	const u32 sh = (a & 3) * 8, mask = iw_mask(size) << sh;
	IwSeen* s = iw_stored(w, iw_ram_word(a));
	if (!s)
	{
		if (w.store_n == IW_STORES)
		{
			w.bad = true;
			return;
		}
		s = &w.store[w.store_n++];
		s->addr = iw_ram_word(a);
		s->mask = s->val = 0;
		s->size = 4;
	}
	s->val = (s->val & ~mask) | (v << sh & mask);
	s->mask |= mask;
}

// SR.MD: an SR op of user mode is illegal (the MMU engine raises it).
static inline bool iw_priv(const IwRun& w) { return (w.g.s_r & 0x40000000u) != 0; }

// SR may change in T and IMASK only. The turn's lowest IMASK must be the loop's own, so no interrupt waits unseen.
static inline void iw_set_sr(IwRun& w, u32 v)
{
	if (((v ^ w.g.s_r) & 0x70008302u) || !iw_priv(w))
		w.bad = true;
	w.g.s_r = (w.g.s_r & ~0xF0u) | (v & 0xF0u);
	w.g.t = v & 1;
	if ((v & 0xF0u) < w.imask)
		w.imask = v & 0xF0u;
}

// One op that is no branch. Anything not listed (FPU, division steps, MAC, SLEEP, banks, store queues) ends the proof.
static inline void iw_op(IwRun& w, u32 op, u32 pc)
{
	IwRegs& g = w.g;
	u32* const r_ = g.gp;
	const u32 n = op >> 8 & 15, m = op >> 4 & 15, d = op & 15;
	const u32 rn = r_[n], rm = r_[m];
	static const u8 k_size[3] = { 1, 2, 4 };
	switch (op >> 12)
	{
	case 0x0:
		switch (d)
		{
		case 0x2:
			if (m == 0 && iw_priv(w)) r_[n] = g.s_r | g.t;
			else if (m == 1) r_[n] = g.g_b;
			else w.bad = true;
			return;
		case 0x3:
			// ocbi, ocbp, ocbwb, and pref outside the store queues: no cache here. movca.l stores.
			if ((m < 8 || m > 11) || (m == 8 && rn >> 26 == 0x38)) w.bad = true;
			return;
		case 0x4: case 0x5: case 0x6: iw_store(w, rn + r_[0], rm, k_size[d - 4]); return;
		case 0x7: g.m_l = rn * rm; return;
		case 0x8:
			if (op == 0x0008) g.t = 0;
			else if (op == 0x0018) g.t = 1;
			else if (op == 0x0028) g.m_h = g.m_l = 0;
			else w.bad = true;
			return;
		case 0x9:
			if (m == 2) r_[n] = g.t;
			else if (op != 0x0009) w.bad = true;
			return;
		case 0xA:
			if (m == 0) r_[n] = g.m_h;
			else if (m == 1) r_[n] = g.m_l;
			else if (m == 2) r_[n] = g.p_r;
			else w.bad = true;
			return;
		case 0xC: r_[n] = (u32)(s32)(s8)iw_load(w, rm + r_[0], 1); return;
		case 0xD: r_[n] = (u32)(s32)(s16)iw_load(w, rm + r_[0], 2); return;
		case 0xE: r_[n] = iw_load(w, rm + r_[0], 4); return;
		}
		break;
	case 0x1: iw_store(w, rn + d * 4, rm, 4); return;
	case 0x2:
		switch (d)
		{
		case 0x0: case 0x1: case 0x2: iw_store(w, rn, rm, k_size[d]); return;
		case 0x4: case 0x5: case 0x6:
			iw_store(w, rn - k_size[d - 4], rm, k_size[d - 4]);
			r_[n] = rn - k_size[d - 4];
			return;
		case 0x8: g.t = (rn & rm) == 0; return;
		case 0x9: r_[n] = rn & rm; return;
		case 0xA: r_[n] = rn ^ rm; return;
		case 0xB: r_[n] = rn | rm; return;
		case 0xC:
		{
			const u32 x = rn ^ rm;
			g.t = !(x & 0xFF) || !(x & 0xFF00) || !(x & 0xFF0000) || !(x & 0xFF000000u);
			return;
		}
		case 0xD: r_[n] = rn >> 16 | rm << 16; return;
		case 0xE: g.m_l = (rn & 0xFFFF) * (rm & 0xFFFF); return;
		case 0xF: g.m_l = (u32)((s32)(s16)rn * (s32)(s16)rm); return;
		}
		break;
	case 0x3:
		switch (d)
		{
		case 0x0: g.t = rn == rm; return;
		case 0x2: g.t = rn >= rm; return;
		case 0x3: g.t = (s32)rn >= (s32)rm; return;
		case 0x5: { const u64 p = (u64)rn * rm; g.m_h = (u32)(p >> 32); g.m_l = (u32)p; return; }
		case 0x6: g.t = rn > rm; return;
		case 0x7: g.t = (s32)rn > (s32)rm; return;
		case 0x8: r_[n] = rn - rm; return;
		case 0xA: { const u64 x = (u64)rn - rm - g.t; r_[n] = (u32)x; g.t = (u32)(x >> 32) & 1; return; }
		case 0xB: { const u32 x = rn - rm; r_[n] = x; g.t = ((rn ^ rm) & (rn ^ x)) >> 31; return; }
		case 0xC: r_[n] = rn + rm; return;
		case 0xD:
		{
			const u64 p = (u64)((s64)(s32)rn * (s32)rm);
			g.m_h = (u32)(p >> 32);
			g.m_l = (u32)p;
			return;
		}
		case 0xE: { const u64 x = (u64)rn + rm + g.t; r_[n] = (u32)x; g.t = (u32)(x >> 32) & 1; return; }
		case 0xF: { const u32 x = rn + rm; r_[n] = x; g.t = (~(rn ^ rm) & (rn ^ x)) >> 31; return; }
		}
		break;
	case 0x4:
		if (d == 0xC)
		{
			const u32 s = rm & 31;
			r_[n] = !(rm >> 31) ? rn << s : s ? (u32)((s32)rn >> (32 - s)) : (u32)((s32)rn >> 31);
			return;
		}
		if (d == 0xD)
		{
			const u32 s = rm & 31;
			r_[n] = !(rm >> 31) ? rn << s : s ? rn >> (32 - s) : 0;
			return;
		}
		switch (op & 0xFF)
		{
		case 0x00: case 0x20: g.t = rn >> 31; r_[n] = rn << 1; return;
		case 0x01: g.t = rn & 1; r_[n] = rn >> 1; return;
		case 0x21: g.t = rn & 1; r_[n] = (u32)((s32)rn >> 1); return;
		case 0x04: g.t = rn >> 31; r_[n] = rn << 1 | rn >> 31; return;
		case 0x05: g.t = rn & 1; r_[n] = rn >> 1 | rn << 31; return;
		case 0x24: r_[n] = rn << 1 | g.t; g.t = rn >> 31; return;
		case 0x25: r_[n] = rn >> 1 | g.t << 31; g.t = rn & 1; return;
		case 0x08: r_[n] = rn << 2; return;
		case 0x09: r_[n] = rn >> 2; return;
		case 0x18: r_[n] = rn << 8; return;
		case 0x19: r_[n] = rn >> 8; return;
		case 0x28: r_[n] = rn << 16; return;
		case 0x29: r_[n] = rn >> 16; return;
		case 0x10: r_[n] = rn - 1; g.t = rn == 1; return;
		case 0x11: g.t = (s32)rn >= 0; return;
		case 0x15: g.t = (s32)rn > 0; return;
		case 0x02: iw_store(w, rn - 4, g.m_h, 4); r_[n] = rn - 4; return;
		case 0x12: iw_store(w, rn - 4, g.m_l, 4); r_[n] = rn - 4; return;
		case 0x22: iw_store(w, rn - 4, g.p_r, 4); r_[n] = rn - 4; return;
		case 0x03: if (!iw_priv(w)) break; iw_store(w, rn - 4, g.s_r | g.t, 4); r_[n] = rn - 4; return;
		case 0x13: iw_store(w, rn - 4, g.g_b, 4); r_[n] = rn - 4; return;
		case 0x06: r_[n] = rn + 4; g.m_h = iw_load(w, rn, 4); return;
		case 0x16: r_[n] = rn + 4; g.m_l = iw_load(w, rn, 4); return;
		case 0x26: r_[n] = rn + 4; g.p_r = iw_load(w, rn, 4); return;
		case 0x07: r_[n] = rn + 4; iw_set_sr(w, iw_load(w, rn, 4)); return;
		case 0x17: r_[n] = rn + 4; g.g_b = iw_load(w, rn, 4); return;
		case 0x0A: g.m_h = rn; return;
		case 0x1A: g.m_l = rn; return;
		case 0x2A: g.p_r = rn; return;
		case 0x0E: iw_set_sr(w, rn); return;
		case 0x1E: g.g_b = rn; return;
		case 0x1B:
		{
			const u32 v = iw_load(w, rn, 1);
			g.t = v == 0;
			iw_store(w, rn, v | 0x80, 1);
			return;
		}
		}
		break;
	case 0x5: r_[n] = iw_load(w, rm + d * 4, 4); return;
	case 0x6:
		switch (d)
		{
		case 0x0: r_[n] = (u32)(s32)(s8)iw_load(w, rm, 1); return;
		case 0x1: r_[n] = (u32)(s32)(s16)iw_load(w, rm, 2); return;
		case 0x2: r_[n] = iw_load(w, rm, 4); return;
		case 0x3: r_[n] = rm; return;
		case 0x4: r_[m] = rm + 1; r_[n] = (u32)(s32)(s8)iw_load(w, rm, 1); return;
		case 0x5: r_[m] = rm + 2; r_[n] = (u32)(s32)(s16)iw_load(w, rm, 2); return;
		case 0x6: r_[m] = rm + 4; r_[n] = iw_load(w, rm, 4); return;
		case 0x7: r_[n] = ~rm; return;
		case 0x8: r_[n] = (rm & 0xFFFF0000u) | (rm & 0xFF) << 8 | (rm >> 8 & 0xFF); return;
		case 0x9: r_[n] = rm >> 16 | rm << 16; return;
		case 0xA: { const u64 x = (u64)0 - rm - g.t; r_[n] = (u32)x; g.t = (u32)(x >> 32) & 1; return; }
		case 0xB: r_[n] = 0u - rm; return;
		case 0xC: r_[n] = rm & 0xFF; return;
		case 0xD: r_[n] = rm & 0xFFFF; return;
		case 0xE: r_[n] = (u32)(s32)(s8)rm; return;
		case 0xF: r_[n] = (u32)(s32)(s16)rm; return;
		}
		break;
	case 0x7: r_[n] = rn + (u32)(s32)(s8)op; return;
	case 0x8:
		switch (n)
		{
		case 0x0: iw_store(w, rm + d, r_[0], 1); return;
		case 0x1: iw_store(w, rm + d * 2, r_[0], 2); return;
		case 0x4: r_[0] = (u32)(s32)(s8)iw_load(w, rm + d, 1); return;
		case 0x5: r_[0] = (u32)(s32)(s16)iw_load(w, rm + d * 2, 2); return;
		case 0x8: g.t = r_[0] == (u32)(s32)(s8)op; return;
		}
		break;
	case 0x9: r_[n] = (u32)(s32)(s16)iw_load(w, pc + 4 + (op & 0xFF) * 2, 2); return;
	case 0xC:
	{
		const u32 i = op & 0xFF;
		switch (n)
		{
		case 0x0: iw_store(w, g.g_b + i, r_[0], 1); return;
		case 0x1: iw_store(w, g.g_b + i * 2, r_[0], 2); return;
		case 0x2: iw_store(w, g.g_b + i * 4, r_[0], 4); return;
		case 0x4: r_[0] = (u32)(s32)(s8)iw_load(w, g.g_b + i, 1); return;
		case 0x5: r_[0] = (u32)(s32)(s16)iw_load(w, g.g_b + i * 2, 2); return;
		case 0x6: r_[0] = iw_load(w, g.g_b + i * 4, 4); return;
		case 0x7: r_[0] = (pc & ~3u) + 4 + i * 4; return;
		case 0x8: g.t = (r_[0] & i) == 0; return;
		case 0x9: r_[0] &= i; return;
		case 0xA: r_[0] ^= i; return;
		case 0xB: r_[0] |= i; return;
		case 0xC: g.t = (iw_load(w, g.g_b + r_[0], 1) & i) == 0; return;
		}
		break;
	}
	case 0xD: r_[n] = iw_load(w, (pc & ~3u) + 4 + (op & 0xFF) * 4, 4); return;
	case 0xE: r_[n] = (u32)(s32)(s8)op; return;
	}
	w.bad = true;
}

static inline u32 iw_fetch(IwRun& w, u32 pc)
{
	pc = iw_phys(w, pc, IW_ACC_I);
	if ((pc & 1) || w.bus->kind(pc) != IW_RAM)
	{
		w.bad = true;
		return 0x0009;
	}
	return w.bus->code(pc);
}

// The op at w.pc, with its delay slot. Returns the ops run.
static inline u32 iw_step(IwRun& w)
{
	const u32 pc = w.pc, op = iw_fetch(w, pc), n = op >> 8 & 15;
	IwRegs& g = w.g;
	u32 to;
	bool slot = true;
	switch (op >> 12)
	{
	case 0x0:
		if ((op & 0xFF) == 0x03) { to = g.gp[n] + pc + 4; g.p_r = pc + 4; break; }
		if ((op & 0xFF) == 0x23) { to = g.gp[n] + pc + 4; break; }
		if (op == 0x000B) { to = g.p_r; break; }
		goto plain;
	case 0x4:
		if ((op & 0xFF) == 0x0B) { to = g.gp[n]; g.p_r = pc + 4; break; }
		if ((op & 0xFF) == 0x2B) { to = g.gp[n]; break; }
		goto plain;
	case 0x8:
		if (n != 0x9 && n != 0xB && n != 0xD && n != 0xF)
			goto plain;
		slot = n >= 0xD;
		to = ((g.t != 0) == (n == 0x9 || n == 0xD)) ? pc + 4 + (u32)(s32)(s8)op * 2 : pc + (slot ? 4 : 2);
		break;
	case 0xA: case 0xB:
		to = pc + 4 + (u32)((s32)(op << 20) >> 19);
		if (op >> 12 == 0xB)
			g.p_r = pc + 4;
		break;
	default:
	plain:
		iw_op(w, op, pc);
		w.pc = pc + 2;
		return 1;
	}
	w.pc = to;
	if (!slot)
		return 1;
	// A branch in a slot is illegal: iw_op knows none. A PC-relative slot op is rare, so it ends the proof.
	const u32 s = iw_fetch(w, pc + 2);
	if (s >> 12 == 0x9 || s >> 12 == 0xD || s >> 8 == 0xC7)
		w.bad = true;
	else
		iw_op(w, s, pc + 2);
	return 2;
}

// The stores left memory as it is.
static inline bool iw_stores_same(const IwRun& w)
{
	for (u32 i = 0; i < w.store_n; i++)
		if ((w.bus->read(w.store[i].addr, 4) ^ w.store[i].val) & w.store[i].mask)
			return false;
	return true;
}

// Runs from pc on a copy until the SH4 is at pc again with the same registers and memory. Then each later turn is the
// same, as long as the memory in seen[] is. w: the caller's buffer. Returns the proof's ops, 0 = no proof.
static inline u32 iw_prove(IwRun& w, IwProof& p, const IwRegs& regs, u32 pc, const IwBus& bus)
{
	p.ops = 0;
	w.bus = &bus;
	w.g = regs;
	w.pc = pc;
	w.imask = regs.s_r & 0xF0u;
	w.store_n = w.read_n = 0;
	w.bad = false;
	u32 ops = 0;
	do
	{
		ops += iw_step(w);
		if (w.bad || ops > IW_MAX_OPS)
			return 0;
	} while (w.pc != pc || memcmp(&w.g, &regs, sizeof(regs)) || !iw_stores_same(w));
	if (w.imask < (regs.s_r & 0xF0u))
		return 0;
	p.regs = regs;
	p.pc = pc;
	p.seen_n = 0;
	for (u32 i = 0; i < w.read_n; i++)
		p.seen[p.seen_n++] = w.read[i];
	// A stored word too: an update that writes it would be overwritten by the next turn.
	for (u32 i = 0; i < w.store_n; i++)
	{
		p.seen[p.seen_n] = w.store[i];
		p.seen[p.seen_n++].val &= w.store[i].mask;
	}
	return p.ops = ops;
}

static inline bool iw_memory_same(const IwProof& p, const IwBus& bus)
{
	for (u32 i = 0; i < p.seen_n; i++)
		if ((bus.read(p.seen[i].addr, p.seen[i].size) & p.seen[i].mask) != p.seen[i].val)
			return false;
	return true;
}

// ---- Which pc to prove: one that comes back in a few slice ends ----
#define IW_SETS 1024
#define IW_NEAR 64         // update runs between two visits of a loop's pc
#define IW_FAIL_MAX 9      // a failed pc waits 8 << fails runs, at most 4096 (~0.15 s)
#define IW_TRIES 4         // a pc without any proof is discarded at its 5th failure in a row
#define IW_DISCARD (1u << 18)	// runs, ~9 s: not for good, as a pc can fail at work and wait later

struct IwEnt { u32 pc, seen, next; u16 hits; u8 fails, good; };

// The pc's entry of its set of two, or the one seen longest ago (iw_candidate takes it over).
static inline IwEnt& iw_find(IwEnt (*sets)[2], u32 pc, u32 run)
{
	IwEnt* s = sets[((pc >> 1) ^ (pc >> 12)) & (IW_SETS - 1)];
	if (s[0].pc == pc)
		return s[0];
	if (s[1].pc == pc)
		return s[1];
	return s[run - s[1].seen > run - s[0].seen];
}

// run: the update runs so far. True: try a proof now.
static inline bool iw_candidate(IwEnt& e, u32 pc, u32 run)
{
	if (e.pc != pc)
	{
		e.pc = pc;
		e.next = run;
		e.hits = e.fails = e.good = 0;
	}
	else if (run - e.seen > IW_NEAR)
		e.hits = 0;
	e.seen = run;
	if (e.hits < 2)
		e.hits++;
	return e.hits >= 2 && (s32)(run - e.next) >= 0;
}

// Returns true when the pc is discarded.
static inline bool iw_failed(IwEnt& e, u32 run)
{
	const bool out = !e.good && e.fails >= IW_TRIES;
	e.next = run + (out ? IW_DISCARD : 8u << e.fails);
	if (!out && e.fails < IW_FAIL_MAX)
		e.fails++;
	return out;
}

// ---- Row JIT CRI IDLE ----
// The idle thread of CRI's ADXM at any address: `for (;;) { if (*stop == 1) sleep(*thread); else { *in = 1; run();
// *in = 0; } }` and run(), which calls each used entry of a 16-entry server table. Literal offsets are free.
#define CRI_LOOP_WORDS 14
#define CRI_RUN_WORDS 18
static const u16 cri_loop[CRI_LOOP_WORDS][2] = {
	{ 0xD200, 0xFF00 }, { 0x6022, 0xFFFF }, { 0x8801, 0xFFFF }, { 0x8B03, 0xFFFF }, { 0x4C0B, 0xFFFF }, { 0x64B2, 0xFFFF },
	{ 0xAFF8, 0xFFFF }, { 0x0009, 0xFFFF }, { 0xD300, 0xFF00 }, { 0xB000, 0xF000 }, { 0x23D2, 0xFFFF }, { 0xD200, 0xFF00 },
	{ 0xAFF2, 0xFFFF }, { 0x22E2, 0xFFFF } };
static const u16 cri_run[CRI_RUN_WORDS][2] = {
	{ 0x2FE6, 0xFFFF }, { 0x2FD6, 0xFFFF }, { 0x2FC6, 0xFFFF }, { 0xD400, 0xFF00 }, { 0x4F22, 0xFFFF }, { 0x9C00, 0xFF00 },
	{ 0x6E43, 0xFFFF }, { 0xA008, 0xFFFF }, { 0x3C4C, 0xFFFF }, { 0x6DE3, 0xFFFF }, { 0x62D2, 0xFFFF }, { 0x2228, 0xFFFF },
	{ 0x8902, 0xFFFF }, { 0x62D2, 0xFFFF }, { 0x420B, 0xFFFF }, { 0x54D1, 0xFFFF }, { 0x7E08, 0xFFFF }, { 0x3EC2, 0xFFFF } };

// The timed run() (value 2): it reads TMU0 around a 32-entry table. Code Veronica, Skies, SA2, JSR, Quake 3 and more.
// Literal loads (Dnxx, 9nxx) match on the opcode and register only.
#define CRI_TIMED_WORDS 46
static const u16 cri_run_timed[CRI_TIMED_WORDS] = {
	0x2FE6, 0x2FD6, 0x2FC6, 0x2FB6, 0x2FA6, 0x2F96, 0x2F86, 0x4F22, 0xDD00, 0x4D0B, 0x0009, 0xD300, 0x4D0B, 0x2302, 0xD200,
	0x6E03, 0x6022, 0x8801, 0x8B02, 0xD100, 0x410B, 0x0009, 0x4D0B, 0x0009, 0xD300, 0x6503, 0x6C03, 0x430B, 0x64E3, 0xD200,
	0x420B, 0x6403, 0x9300, 0x6403, 0x3433, 0x8B07, 0xD500, 0xD200, 0xD100, 0x21E2, 0x22C2, 0x6352, 0x334C, 0x2532, 0x4D0B,
	0x0009 };

// Returns 1 (or 2: timed run(), only with level 2) when this 4-opcode block is the loop's head, else 0.
static inline int cri_idle_rule(u32 addr, u32 opcodes, u16 (*read16)(u32), int level = 1)
{
	if (opcodes != 4)
		return 0;
	for (u32 i = 0; i < CRI_LOOP_WORDS; i++)
		if ((read16(addr + i * 2) & cri_loop[i][1]) != cri_loop[i][0])
			return 0;
	const u32 bsr = addr + 18;
	const u32 run = bsr + 4 + (u32)((s32)((u32)read16(bsr) << 20) >> 19);
	u32 i = 0;
	while (i < CRI_RUN_WORDS && (read16(run + i * 2) & cri_run[i][1]) == cri_run[i][0])
		i++;
	if (i == CRI_RUN_WORDS)
		return 1;
	if (level < 2)
		return 0;
	for (i = 0; i < CRI_TIMED_WORDS; i++)
	{
		const u16 w = read16(run + i * 2), t = cri_run_timed[i];
		if ((t >> 12 == 0xD || t >> 12 == 0x9 ? w & 0xFF00 : w) != t)
			return 0;
	}
	return 2;
}

// The thread also decodes sound and video. Only a turn near the shortest of the last ~0.5 to 1 s did nothing.
#define CRI_WINDOW 100000000u
#define CRI_SLICES 16      // timeslices an idle turn skips, as JIT TASK IDLE LONG
#define CRI_LONG   24      // slices of a turn that is never idle

struct CriTurn { u32 last, start, low, low_old, valid; };

// now: SH4 cycles; slice: cycles in one. Returns the slices to skip. An interrupt clears valid.
static inline u32 cri_turn(CriTurn& c, u32 now, u32 slice)
{
	const u32 d = now - c.last;
	const bool timed = c.valid && d < CRI_LONG * slice;
	if (now - c.start > CRI_WINDOW)
	{
		c.low_old = c.start ? c.low : 0xFFFFFFFFu;
		c.low = 0xFFFFFFFFu;
		c.start = now | 1;
	}
	c.valid = 1;
	u32 skip = 0;
	if (timed)
	{
		if (d < c.low)
			c.low = d;
		const u32 low = c.low < c.low_old ? c.low : c.low_old;
		if (d <= low + low / 4 + 64)
			skip = CRI_SLICES;
	}
	c.last = now + skip * slice;
	return skip;
}
