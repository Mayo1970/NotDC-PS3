#pragma once
// Row JIT D3D LOOPS: two loops of Windows CE's Direct3D driver (DDHAL.DLL, Sega Rally 2) as native code: the indexed
// triangle draw at 10013A80 and the clip test at 10018418. Bit-exact; misc/ddloop_check runs them against the SH4 code.
#include "ps3_jit_nlloop.h"

// The heads: the draw at a call's first strip, then after an even or an odd vertex of a strip; the clip test.
enum { DD_DONE, DD_START, DD_EVEN, DD_ODD, DD_CLIP };
// The draw's code from 10013ACE and the clip test's from 10018476: length, heads and end, in bytes from there.
enum { DD_DRAW_LEN = 0x120, DD_START_OFS = 0x06, DD_EVEN_OFS = 0x94, DD_ODD_OFS = 0xDA, DD_CLIP_LEN = 0x42, DD_CLIP_OFS = 0x06 };
#define DD_DRAW_HASH 0xE220C903D180135Aull
#define DD_CLIP_HASH 0xE6953A62E05BA367ull
// A batch is 8 vertices: a strip's first triangle takes 3 of them at once.
enum { DD_BATCH = 8, DD_FIRST = 3 };

// The guest's memory as the MMU JIT's blocks read it: the JTC of this mode (its base is a host address below 4 GB), and
// what fills an entry without an exception.
struct DdMem
{
	const JtcEntry* jtc;
	u32 mask;   // its entries - 1
	bool (*fill)(u32 va);
};
// The last page a run read through DdMem.
struct DdPage { u32 tag; const u8* p; };

// What a run did: SH4 cycles, where the SH4 is now, vertices (0: nothing ran), records flushed to memory.
struct DdRun { u32 cycles, at, n, flushed; };

static inline bool dd_page(const DdMem& m, DdPage& c, u32 va)
{
	const u32 tag = va & ~0x3FFu;
	if (c.tag == tag)
		return true;
	const JtcEntry& e = m.jtc[(va >> 10) & m.mask];
	if (e.tag != tag && (!m.fill(va) || e.tag != tag))
		return false;
	c.tag = tag;
	c.p = (const u8*)(uintptr_t)e.base;
	return true;
}

// n words at va; tmp takes a vertex that lies over a page end. 0: a page without a translation.
static inline const u32* dd_words(const DdMem& m, DdPage& c, u32 va, u32 n, u32* tmp)
{
	if (!dd_page(m, c, va))
		return 0;
	const u32 o = va & 0x3FF;
	if (o + n * 4 <= 0x400)
		return (const u32*)(c.p + o);
	const u32 k = (0x400 - o) / 4;
	memcpy(tmp, c.p + o, k * 4);
	if (!dd_page(m, c, va + k * 4))
		return 0;
	memcpy(tmp + k, c.p, (n - k) * 4);
	return tmp;
}

static inline bool dd_half(const DdMem& m, DdPage& c, u32 va, u32* v)
{
	if (!dd_page(m, c, va))
		return false;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
	*v = *(const u16*)(c.p + ((va & 0x3FE) ^ 2));
#else
	*v = *(const u16*)(c.p + (va & 0x3FE));
#endif
	return true;
}

// ftrv of (x, y, z, 1) for n vertices, two a turn for the PPE's latencies. An odd one runs twice: room for one more.
static inline void dd_xform(const f32* m, const u32** vp, u32 n, f32 (*o)[DD_BATCH + 1])
{
	const f32 m0 = m[0], m1 = m[1], m2 = m[2], m3 = m[3], m4 = m[4], m5 = m[5], m6 = m[6], m7 = m[7];
	const f32 m8 = m[8], m9 = m[9], m10 = m[10], m11 = m[11], m12 = m[12], m13 = m[13], m14 = m[14], m15 = m[15];
	vp[n] = vp[n - 1];
	for (u32 i = 0; i < n; i += 2)
	{
		const f32* const a = (const f32*)vp[i];
		const f32* const b = (const f32*)vp[i + 1];
		const f32 ax = a[0], bx = b[0], ay = a[1], by = b[1], az = a[2], bz = b[2];
		f32 a0 = m0 * ax, a1 = m1 * ax, a2 = m2 * ax, a3 = m3 * ax;
		f32 b0 = m0 * bx, b1 = m1 * bx, b2 = m2 * bx, b3 = m3 * bx;
		a0 = NL_FMA(m4, ay, a0); a1 = NL_FMA(m5, ay, a1); a2 = NL_FMA(m6, ay, a2); a3 = NL_FMA(m7, ay, a3);
		b0 = NL_FMA(m4, by, b0); b1 = NL_FMA(m5, by, b1); b2 = NL_FMA(m6, by, b2); b3 = NL_FMA(m7, by, b3);
		a0 = NL_FMA(m8, az, a0); a1 = NL_FMA(m9, az, a1); a2 = NL_FMA(m10, az, a2); a3 = NL_FMA(m11, az, a3);
		b0 = NL_FMA(m8, bz, b0); b1 = NL_FMA(m9, bz, b1); b2 = NL_FMA(m10, bz, b2); b3 = NL_FMA(m11, bz, b3);
		a0 += m12; a1 += m13; a2 += m14; a3 += m15;
		b0 += m12; b1 += m13; b2 += m14; b3 += m15;
		o[0][i] = a0; o[1][i] = a1; o[2][i] = a2; o[3][i] = a3;
		o[0][i + 1] = b0; o[1][i + 1] = b1; o[2][i + 1] = b2; o[3][i + 1] = b3;
	}
}

static inline u32 dd_bits(f32 v)
{
	u32 b;
	memcpy(&b, &v, 4);
	return b;
}

// The draw from a head until the cycles, the room or the indices end. out: where the next record to flush goes (32-byte
// aligned), room: the records that fit there. The newest record stays in the store queue, as the SH4 code leaves it.
// ta: out is the TA stream. It ends before a record that is no vertex, and what follows the records there is free.
static inline DdRun dd_draw_run(NlState& s, const DdMem& mem, u32 at, u32* out, u32 room, bool ta, s32 cyc, u32* sq)
{
	u32* const g = s.g;
	f32* const f = s.f;
	DdRun rv = { 0, at, 0, 0 };
	const u32 base = g[10], end = g[12];
	u32 r6 = g[6], r7 = g[7], r11 = g[11], r13 = g[13];
	if ((base & 3) || (r11 & 1))
		return rv;
	const f32 ox = f[8], oy = f[9];
	DdPage ip = { 1, 0 }, vpg = { 1, 0 };
	const u32* vp[DD_BATCH + 1];
	u32 tmp[DD_BATCH][8], pend[8];
	f32 o[4][DD_BATCH + 1], q = 0, x = 0, y = 0, o0 = 0, o2 = 0, o3 = 0;
	// pend: the record in the store queue; the next one flushes it, with the end of strip in it after a mismatch.
	u32 have = at != DD_START;
	if (have)
	{
		memcpy(pend, &sq[(g[14] & 0x20) >> 2], 32);
		if (ta && pend[0] >> 29 != 7)
			return rv;
	}

	while (at != DD_DONE)
	{
		u32 n = 0, ends = 0;           // ends, bit i: vertex i starts a strip, so the record before it ends one
		const u32 w6 = r6, w7 = r7, w11 = r11, w13 = r13, wat = at, wc = rv.cycles;
		const u32 fit = room - rv.flushed;
		const u32 lim = fit < DD_BATCH ? fit : (u32)DD_BATCH;
		while (at != DD_DONE && cyc - (s32)rv.cycles >= 0 && n < lim)
		{
			u32 i0 = r13, i1, i2, p = r11, k = 20, key = r6;
			if (at != DD_START)
			{
				u32 a, b, c;
				if (!dd_half(mem, ip, p, &a) || !dd_half(mem, ip, p + 2, &b) || !dd_half(mem, ip, p + 4, &c))
					break;
				// The winding turns at each vertex of a strip, so the two old ones stand at other places.
				const u32 nv = at == DD_EVEN ? b : c;
				key = (at == DD_EVEN ? c : b) << 16 | a;
				if (key == r7)
				{
					const u32 va = base + ((u32)(s32)(s16)nv << 5);
					if (!(vp[n] = dd_words(mem, vpg, va, 8, tmp[n])))
						break;
					NL_TOUCH(vp[n]);
					n++;
					r6 = key;
					r7 = nv << 16 | r7 >> 16;
					r13 = va + 32;
					r11 += 6;
					rv.cycles += 6 + 10;
					at = r11 == end ? DD_DONE : at == DD_EVEN ? DD_ODD : DD_EVEN;
					continue;
				}
				i0 = (u32)(s32)(s16)a;
				p += 2;
				k += 6 + 2 + 3;
			}
			if (n + DD_FIRST > lim || !dd_half(mem, ip, p, &i1) || !dd_half(mem, ip, p + 2, &i2))
				break;
			const u32 va = base + ((u32)(s32)(s16)i2 << 5);
			if (!(vp[n] = dd_words(mem, vpg, base + (i0 << 5), 8, tmp[n])) ||
			    !(vp[n + 1] = dd_words(mem, vpg, base + ((u32)(s32)(s16)i1 << 5), 8, tmp[n + 1])) ||
			    !(vp[n + 2] = dd_words(mem, vpg, va, 8, tmp[n + 2])))
				break;
			NL_TOUCH(vp[n]);
			NL_TOUCH(vp[n + 1]);
			NL_TOUCH(vp[n + 2]);
			if (at != DD_START)
				ends |= 1u << n;
			n += DD_FIRST;
			r6 = key;
			r7 = i2 << 16 | i1;
			r13 = va + 32;
			r11 = p + 4;
			rv.cycles += k;
			at = r11 == end ? DD_DONE : DD_EVEN;
		}
		if (!n)
			break;

		u32* d = out + rv.flushed * 8;
		const u32 cnt = have + n - 1;      // the records this batch flushes
		// RAM: the line this batch fills only in part comes from memory; dcbz makes the full ones below.
		if (!ta)
			NL_TOUCH(d + cnt * 8);
		dd_xform(s.m, vp, n, o);
		if (ta)
		{
			// The first row is the parameter word, which the matrix makes a constant for finite vertices.
			u32 types = 7;
			for (u32 i = 0; i < n; i++)
				types &= dd_bits(o[0][i]) >> 29;
			if (types != 7)
			{
				r6 = w6; r7 = w7; r11 = w11; r13 = w13; at = wat; rv.cycles = wc;
				break;
			}
		}
		u32 todo = cnt;
#define DD_LINE() do { if (((uintptr_t)d & 127) == 0 && (ta || todo >= 4)) NL_ZERO_LINE(d); } while (0)
		if (have)
		{
			DD_LINE();
			memcpy(d, pend, 32);
			if (ends & 1)
				d[0] = 0xFFFFFFFFu;
			d += 8;
			todo--;
		}
		for (u32 i = 0; i < n; i++)
		{
			u32* const e = i == n - 1 ? pend : d;
			if (e == d)
				DD_LINE();
			const u32* const v = vp[i];
			const f32 qi = 1.0f / o[3][i];
			const f32 xi = o[1][i] * qi, yi = o[2][i] * qi;
			const u32 v4 = v[4], v5 = v[5], v6 = v[6], v7 = v[7];
			if (ends >> (i + 1) & 1)
				e[0] = 0xFFFFFFFFu;
			else
				((f32*)e)[0] = o[0][i];
			((f32*)e)[1] = xi + ox;
			((f32*)e)[2] = yi + oy;
			((f32*)e)[3] = qi;
			e[4] = v6;
			e[5] = v7;
			e[6] = v4;
			e[7] = v5;
			q = qi;
			x = xi;
			y = yi;
			d += 8;
			todo--;
		}
#undef DD_LINE
		have = 1;
		o0 = o[0][n - 1];
		o2 = o[2][n - 1];
		o3 = o[3][n - 1];
		rv.n += n;
		rv.flushed += cnt;
	}
	if (!rv.n)
		return rv;

	// The SH4 state after the last vertex.
	f[0] = o0;
	f[1] = x + ox;
	f[2] = y + oy;
	f[3] = q;
	f[4] = o2;
	f[5] = o3;
	memcpy(&f[6], pend + 6, 8);
	memcpy(&f[10], pend + 4, 8);
	g[0] = 5;
	g[6] = r6;
	g[7] = r7;
	g[11] = r11;
	g[13] = r13;
	g[14] += rv.n * 32;
	memcpy(&sq[(g[14] & 0x20) >> 2], pend, 32);
	memcpy(&sq[(~g[14] & 0x20) >> 2], out + (rv.flushed - 1) * 8, 32);
	*s.t = at == DD_DONE;
	rv.at = at;
	return rv;
}

// v > 0 and v < 0 from the bits of v, as 0 or 1; a NaN is neither.
static inline u32 dd_pos(u32 b) { return (u32)(b - 1) < 0x7F800000u; }
static inline u32 dd_neg(u32 b) { return (u32)(b - 0x80000001u) < 0x7F800000u; }

// The clip test from its head until the cycles or the vertices end, or no visible part is possible.
static inline DdRun dd_clip_run(NlState& s, const DdMem& mem, s32 cyc)
{
	u32* const g = s.g;
	f32* const f = s.f;
	DdRun rv = { 0, DD_CLIP, 0, 0 };
	if ((g[4] & 3) || f[4] != 0.0f)
		return rv;
	DdPage vpg = { 1, 0 };
	const u32* vp[DD_BATCH + 1];
	u32 tmp[DD_BATCH][8];
	// o: the rows X, Y, Z, W; c: X - W, Y - W, Z - W, whose signs are the SH4 code's compares.
	f32 o[4][DD_BATCH + 1], c[3][DD_BATCH];
	u32 r1 = 0, r2 = g[2], r3 = g[3], r4 = g[4], r5 = g[5], li = 0;
	while (rv.at == DD_CLIP && cyc - (s32)rv.cycles >= 0)
	{
		const u32 lim = r5 - 1 < DD_BATCH ? r5 : (u32)DD_BATCH;
		u32 n = 0;
		while (n < lim && (vp[n] = dd_words(mem, vpg, r4 + n * 32, 3, tmp[n])))
		{
			NL_TOUCH((const u8*)vp[n] + 256);
			n++;
		}
		if (!n)
			break;
		dd_xform(s.m, vp, n, o);
		for (u32 i = 0; i < n; i++)
		{
			const f32 w = o[3][i];
			c[0][i] = o[0][i] - w;
			c[1][i] = o[1][i] - w;
			c[2][i] = o[2][i] - w;
		}
		for (u32 i = 0; i < n && rv.at == DD_CLIP && cyc - (s32)rv.cycles >= 0; i++)
		{
			const u32 z = dd_bits(o[2][i]);
			r1 = dd_neg(dd_bits(o[1][i])) << 6 | dd_neg(dd_bits(o[0][i])) << 5 | dd_pos(dd_bits(c[1][i])) << 4 |
			     dd_pos(dd_bits(c[0][i])) << 3 | dd_pos(dd_bits(c[2][i])) << 2 | dd_neg(z) << 1 | dd_pos(z);
			r3 &= r1;
			r2 |= r1;
			rv.cycles += 16;
			rv.n++;
			r4 += 32;
			li = i;
			if (r2 & 2)
			{
				if ((s32)r3 <= 0)
				{
					rv.at = DD_DONE;
					*s.t = 0;
					break;
				}
				rv.cycles += 2;
			}
			*s.t = !--r5;
			if (!r5)
				rv.at = DD_DONE;
		}
	}
	if (!rv.n)
		return rv;
	for (u32 k = 0; k < 4; k++)
		f[k] = o[k][li];
	g[0] = g[2] = r2;
	g[1] = r1;
	g[3] = r3;
	g[4] = r4;
	g[5] = r5;
	return rv;
}
