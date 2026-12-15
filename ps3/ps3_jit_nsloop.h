#pragma once
// Row JIT NINJA STRIP: the strip copy loop of Sega's Ninja library (Napple Tale 8C14D472, also in Skies of Arcadia, SA2,
// Code Veronica and others) as native code. Bit-exact; misc/nsloop_check runs it against the SH4 code.
#include "ps3_jit_nlloop.h"

// The code from the strip head, NS_LEN bytes, must have the hash. Heads, in bytes from there: a strip's start, its middle
// vertices, its last vertex. Each vertex is two 32-byte records (64-byte TA vertex).
enum { NS_LEN = 0x114, NS_STRIP_OFS = 0x00, NS_MID_OFS = 0x84, NS_LAST_OFS = 0xDC };
#define NS_HASH 0xB30216E96E3A4FD0ull
enum { NS_DONE, NS_STRIP, NS_MID, NS_LAST };

// What a run did: SH4 cycles, where the SH4 is now, records sent (0: nothing ran).
struct NsRun { u32 cycles, at, n; };

static inline u32 ns_ofs(u32 at) { return at == NS_STRIP ? NS_STRIP_OFS : at == NS_MID ? NS_MID_OFS : at == NS_LAST ? NS_LAST_OFS : NS_LEN; }

// len bytes at a, all in main RAM without a wrap of the 16 MB image.
static inline bool ns_ok(u32 a, u32 len)
{
	return ((a >> 26) & 7) == 3 && a < 0xE0000000u && (a & 0x00FFFFFFu) + len <= 0x01000000u;
}

// mov.w: the image holds 32-bit words in host order.
static inline u32 ns_rd16(const u8* ram, u32 a)
{
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
	return (u32)(s32) * (const s16*)(ram + ((a & 0x00FFFFFEu) ^ 2));
#else
	return (u32)(s32) * (const s16*)(ram + (a & 0x00FFFFFEu));
#endif
}

static inline f32 ns_f(u32 b)
{
	f32 v;
	memcpy(&v, &b, 4);
	return v;
}

static inline u32 ns_b(f32 v)
{
	u32 b;
	memcpy(&b, &v, 4);
	return b;
}

// From a head until the cycles, the room or the strips end. out: the TA stream, 32-byte aligned; room: its records.
static inline NsRun ns_run(NlState& s, const u8* ram, u32* out, u32 room, s32 cyc, u32* sq, u32 at)
{
	u32* const g = s.g;
	f32* const f = s.f;
	NsRun rv = { 0, at, 0 };
	u32 r0 = g[0], r1 = g[1], r2 = g[2], r3 = g[3], r4 = g[4], r7 = g[7], r8 = g[8], r9 = g[9], r10 = g[10];
	u32 ul = *s.ul, t = *s.t;
	const u32 r5 = g[5], r6 = g[6], r11 = g[11], r12 = g[12];
	if ((r7 & 31) || (r5 & 3) || (r4 & 1) || (r11 >> 29) != 7 || (r12 >> 29) != 7)
		return rv;
	const f32 f4 = f[4], f5 = f[5], f6 = f[6], f7 = f[7], f8 = f[8], f9 = f[9];
	f32 f0 = f[0], f1 = f[1], f2 = f[2], f3 = f[3], f10 = f[10], f11 = f[11];
	// A vertex's first half leaves words 6 and 7 of its store queue as they are.
	const u32 h = (r7 & 0x20) >> 2, q6 = sq[h + 6], q7 = sq[h + 7];
	u32* o = out;
#define NS_W(a) ((const u32*)(ram + ((a) & 0x00FFFFFFu)))

	while (at != NS_DONE && cyc - (s32)rv.cycles >= 0 && room - rv.n >= 2)
	{
		u32 c, u = 0, v = 0, vn = 0, r4n = r4, pcw = r11;
		if (at == NS_STRIP)
		{
			// Count, then index, u, v of the first two vertices; the first one's both halves go out here.
			if (!ns_ok(r4, 14))
				break;
			const u32 n0 = ns_rd16(ram, r4), n = (s32)n0 < 0 ? 0 - n0 : n0;
			const u32 va = r5 + (ns_rd16(ram, r4 + 2) << 5);
			vn = r5 + (ns_rd16(ram, r4 + 8) << 5);
			if (n < 3 || !ns_ok(va, 32) || !ns_ok(vn, 16))
				break;
			const u32* const src = NS_W(va);
			f10 = (f32)(s32)ns_rd16(ram, r4 + 4) * f8;
			f11 = (f32)(s32)ns_rd16(ram, r4 + 6) * f8;
			f1 = ns_f(src[1]);
			f2 = ns_f(src[2]);
			f3 = ns_f(src[3]);
			r9 = va + 16;
			u = ns_rd16(ram, r4 + 10);
			v = ns_rd16(ram, r4 + 12);
			r4n = r4 + 14;
			r2 += n;
			r3 += n;
			r8 = n - 2;
			t = (s32)n0 >= 0;
			c = t ? 37 : 38;
		}
		else
		{
			if ((r9 & 3) || !ns_ok(r9, 16))
				break;
			if (at == NS_MID)
			{
				vn = r5 + (ns_rd16(ram, r4) << 5);
				if (!ns_ok(r4, 6) || !ns_ok(vn, 16))
					break;
				u = ns_rd16(ram, r4 + 2);
				v = ns_rd16(ram, r4 + 4);
				r4n = r4 + 6 + r6;
				t = !--r8;
				c = 22;
			}
			else
			{
				pcw = r12;
				t = !--r1;
				c = t ? 9 : 11;
			}
		}

		if (((uintptr_t)o & 127) == 0)
			NL_ZERO_LINE(o);
		o[0] = pcw;
		o[1] = ns_b(f1);
		o[2] = ns_b(f2);
		o[3] = ns_b(f3);
		o[4] = ns_b(f10);
		o[5] = ns_b(f11);
		o[6] = q6;
		o[7] = q7;
		// The second half: offset colour from the vertex, base colour one above it.
		const u32* const w = NS_W(r9);
		const f32 a = ns_f(w[0]) * f4, rr = ns_f(w[1]) + f5, gg = ns_f(w[2]) + f6, bb = ns_f(w[3]) + f7;
		f0 = a;
		f1 = rr + f9;
		f2 = gg + f9;
		f3 = bb + f9;
		o[8] = ns_b(a);
		o[9] = ns_b(f1);
		o[10] = ns_b(f2);
		o[11] = ns_b(f3);
		o[12] = ns_b(a);
		o[13] = ns_b(rr);
		o[14] = ns_b(gg);
		o[15] = ns_b(bb);
		o += 16;
		rv.n += 2;
		rv.cycles += c;
		r7 += 64;
		r9 += 16;

		if (at == NS_LAST)
		{
			at = t ? NS_DONE : NS_STRIP;
			continue;
		}
		// The next vertex's first half is loaded ahead, as the loop's head wants it.
		const u32* const nx = NS_W(vn);
		f0 = ns_f(nx[0]);
		f1 = ns_f(nx[1]);
		f2 = ns_f(nx[2]);
		f3 = ns_f(nx[3]);
		f10 = (f32)(s32)u * f8;
		f11 = (f32)(s32)v * f8;
		r9 = vn + 16;
		r10 = v;
		ul = v;
		r4 = r4n;
		r0 = r4 + 6;
		at = at == NS_STRIP || !t ? NS_MID : NS_LAST;
	}
#undef NS_W
	if (!rv.n)
		return rv;

	g[0] = r0;
	g[1] = r1;
	g[2] = r2;
	g[3] = r3;
	g[4] = r4;
	g[7] = r7;
	g[8] = r8;
	g[9] = r9;
	g[10] = r10;
	f[0] = f0;
	f[1] = f1;
	f[2] = f2;
	f[3] = f3;
	f[10] = f10;
	f[11] = f11;
	*s.ul = ul;
	*s.t = t;
	memcpy(&sq[h], o - 16, 24);
	memcpy(&sq[h ^ 8], o - 8, 32);
	rv.at = at;
	return rv;
}
