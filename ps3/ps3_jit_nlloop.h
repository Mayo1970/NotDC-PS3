#pragma once
// Row JIT NL LOOP: the specular strip loop of Sega's NAOMI library (DOA2 8C101BA6) as native code. Each vertex goes
// straight into the TA stream. Results are bit-exact with the JIT's; misc/nlloop_check runs it against the SH4 code.

// The loop head is the hook; the code from NL_BACK before it, NL_LEN bytes, must have the hash nl_hash gives.
enum { NL_BACK = 0x1E, NL_LEN = 0xD6, NL_DONE = 0x90, NL_BATCH = 8 };
#define NL_HASH 0xCB3F3DD123467E9Dull

// What nl_run returns: the cycles it used << 2, and where the SH4 is now. NL_NONE: nothing ran.
enum { NL_NONE = 0, NL_HEAD = 1, NL_RTS = 2 };

#ifdef __PPU__
#define NL_ZERO_LINE(p) __asm__ volatile("dcbz 0,%0" : : "r"(p) : "memory")
#define NL_TOUCH(p)     __asm__ volatile("dcbt 0,%0" : : "r"(p))
// a >= 0 ? b : c without a branch.
static inline f32 nl_sel(f32 a, f32 b, f32 c)
{
	f32 d;
	__asm__("fsel %0,%1,%2,%3" : "=f"(d) : "f"(a), "f"(b), "f"(c));
	return d;
}
// The JIT's ftrc: toward zero, saturated.
static inline void nl_ftrc(s32* p, f32 a)
{
	f64 t;
	__asm__("fctiwz %0,%1" : "=f"(t) : "f"(a));
	__asm__ volatile("stfiwx %1,0,%2" : "=m"(*p) : "f"(t), "r"(p));
}
#else
#define NL_ZERO_LINE(p) memset((p), 0, 128)
#define NL_TOUCH(p)     ((void)(p))
static inline f32 nl_sel(f32 a, f32 b, f32 c) { return a >= 0.0f ? b : c; }
static inline void nl_ftrc(s32* p, f32 a)
{
	*p = a >= 2147483648.0f ? 0x7FFFFFFF : a >= -2147483648.0f ? (s32)a : (s32)0x80000000;
}
#endif

#define NL_FMA(a, b, c) __builtin_fmaf((a), (b), (c))

// The SH4 state by parts: g = R0-R15, f = FR0-FR15, m = XF0-XF15, ul = FPUL.
struct NlState
{
	const f32* m;
	f32* f;
	u32* g;
	u32* t;
	u32* ul;
};

static inline u64 nl_hash(u32 pc, u16 (*rd)(u32), u32 back = NL_BACK, u32 len = NL_LEN)
{
	u64 h = 0xCBF29CE484222325ull;
	for (u32 i = 0; i < len; i += 2)
		h = (h ^ rd(pc - back + i)) * 0x100000001B3ull;
	return h;
}

// p is in the stream's 16 MB of main RAM, aligned, with room for a vertex and a strip header.
static inline bool nl_ok(u32 p, u32 seg)
{
	return ((p ^ seg) & 0xFF000003u) == 0 && (p & 0x00FFFFFFu) <= 0x00FFFF80u;
}

// Runs vertices from the loop head until the cycles, the room or the strips end. ram: the 16 MB image. out: the TA
// stream, 32-byte aligned. A vertex whose next one it cannot read stays with the JIT.
static inline u32 nl_run(NlState& s, const u8* ram, u32* out, u32 room, s32 cyc, u32* sq, u32 (*slow)(u32), u32* done)
{
	u32* const g = s.g;
	f32* const f = s.f;
	const f32* const m = s.m;
	u32 r3 = g[3], r4 = g[4], r6 = g[6], cur = g[14] - 8;
	const u32 seg = r4 & 0xFF000000u, table = g[8];
	*done = 0;
	if (((seg >> 24) & 0x1C) != 0x0C || seg >= 0xE0000000u || !nl_ok(r4, seg) || !nl_ok(cur, seg) || !r3 || !room)
		return NL_NONE;
#define NL_PTR(a) ((const u32*)(ram + ((a) & 0x00FFFFFFu)))
	if (memcmp(NL_PTR(cur), &f[4], 8) != 0)
		return NL_NONE;

	const f32 m0 = m[0], m1 = m[1], m2 = m[2], m4 = m[4], m5 = m[5], m6 = m[6];
	const f32 m8 = m[8], m9 = m[9], m10 = m[10], m12 = m[12], m13 = m[13], m14 = m[14];
	const f32 l0 = f[12], l1 = f[13], l2 = f[14], amb = f[15], h0 = f[8], h1 = f[9], h2 = f[10];

	const u32* vp[NL_BATCH + 1];
	u32 pcw[NL_BATCH], ucost[NL_BATCH];
	f32 vw[NL_BATCH + 1], vx[NL_BATCH + 1], vy[NL_BATCH + 1], nl[NL_BATCH + 1], nh[NL_BATCH + 1], vi[NL_BATCH];
	f32 iw[NL_BATCH];
	s32 idx[NL_BATCH + 1];
	u32 total = 0, used = 0, r0 = 0, last = 0, lastofs = 0, ln = 0;
	u32* o = out;
	bool fin = false, stop = false, lastlit = false;

	do
	{
		// The strip walk: each vertex is 32 bytes in the stream, or a flag and an offset back to an earlier one.
		const u32 lim = room - total < NL_BATCH ? room - total : (u32)NL_BATCH;
		s32 left = cyc - (s32)used;
		u32 n = 0, c = 0;
		while (n < lim && left >= 0)
		{
			const u32* rec = NL_PTR(r4);
			u32 nr3 = r3 - 1, nr4 = r4, next = r4 - 32, w0 = rec[0], pw = r6;
			// k, lit: the SH4 cycles of the JIT's blocks on this path, one per instruction that is not an FPU one.
			u32 k = 7 + 3, lit = 4;
			bool end = false, chain = false;
			if (!nr3)
			{
				// The strip's last vertex; a header with bit 7 starts the next strip.
				pw = (u32)((s32)(r6 + 64) >> 1);
				k += (s32)w0 > 0 ? 6 : 4;
				chain = (s32)w0 > 0 && (w0 & 0x80);
				end = !chain;
				if (chain)
				{
					nr3 = rec[1];
					stop = !nr3;
					rec += 2;
					nr4 += 8;
					w0 = rec[0];
				}
			}
			if (end)
				k += 6 + 1;
			else
			{
				const u32 back = (w0 & 1) ^ 1;
				next = nr4 + (back ? 8 + rec[1] : 0);
				nr4 += back ? 8 : 32;
				lit += back;
				k += (chain ? 10 : 8 - back) + 2;
			}
			if (stop || !nl_ok(nr4, seg) || (!end && !nl_ok(next, seg)))
			{
				stop = true;
				break;
			}
			NL_TOUCH(NL_PTR(nr4) + 24);
			NL_TOUCH(NL_PTR(next));
			vp[n] = NL_PTR(cur);
			last = cur;
			pcw[n] = pw;
			ucost[n] = lit;
			n++;
			c += k;
			left -= (s32)k;
			r0 = w0;
			r3 = nr3;
			r4 = nr4;
			r6 += 32;
			cur = next;
			if (end)
			{
				fin = true;
				break;
			}
		}
		if (!n)
			break;
		ln = n;
		vp[n] = vp[n - 1];

		// Two vertices a turn, so the PPE's 10-cycle chains fill each other's gaps. An odd one runs twice.
		for (u32 i = 0; i < n; i += 2)
		{
			const f32* const a = (const f32*)vp[i];
			const f32* const b = (const f32*)vp[i + 1];
			const f32 ax = a[0], bx = b[0], ay = a[1], by = b[1], az = a[2], bz = b[2];
			const f32 an = a[4], bn = b[4], ao = a[5], bo = b[5], am = a[3], bm = b[3];
			f32 aw = m0 * ax, aX = m1 * ax, aY = m2 * ax, al = l0 * an, ah = h0 * an;
			f32 bw = m0 * bx, bX = m1 * bx, bY = m2 * bx, bl = l0 * bn, bh = h0 * bn;
			aw = NL_FMA(m4, ay, aw); aX = NL_FMA(m5, ay, aX); aY = NL_FMA(m6, ay, aY);
			al = NL_FMA(l1, ao, al); ah = NL_FMA(h1, ao, ah);
			bw = NL_FMA(m4, by, bw); bX = NL_FMA(m5, by, bX); bY = NL_FMA(m6, by, bY);
			bl = NL_FMA(l1, bo, bl); bh = NL_FMA(h1, bo, bh);
			aw = NL_FMA(m8, az, aw); aX = NL_FMA(m9, az, aX); aY = NL_FMA(m10, az, aY);
			al = NL_FMA(l2, am, al); ah = NL_FMA(h2, am, ah);
			bw = NL_FMA(m8, bz, bw); bX = NL_FMA(m9, bz, bX); bY = NL_FMA(m10, bz, bY);
			bl = NL_FMA(l2, bm, bl); bh = NL_FMA(h2, bm, bh);
			aw += m12; aX += m13; aY += m14;
			bw += m12; bX += m13; bY += m14;
			vw[i] = aw; vx[i] = aX; vy[i] = aY; nl[i] = al; nh[i] = ah;
			vw[i + 1] = bw; vx[i + 1] = bX; vy[i + 1] = bY; nl[i + 1] = bl; nh[i + 1] = bh;
			nl_ftrc(&idx[i], ah);
			nl_ftrc(&idx[i + 1], bh);
		}

		for (u32 i = 0; i < n; i++)
		{
			u32* const d = o + i * 8;
			if (((uintptr_t)d & 127) == 0)
				NL_ZERO_LINE(d);
			const f32 q = 1.0f / vw[i];
			const u32 tu = vp[i][6], tv = vp[i][7];
			const f32 li = nl_sel(nl[i], amb + nl[i], amb);
			d[0] = pcw[i];
			d[4] = tu;
			d[5] = tv;
			((f32*)d)[6] = li;
			((f32*)d)[1] = vx[i] * q;
			((f32*)d)[2] = vy[i] * q;
			((f32*)d)[3] = q;
			iw[i] = q;
			vi[i] = li;
		}

		// The highlight: a power table, read above index 309 and only for a lit vertex.
		for (u32 i = 0; i < n; i++)
		{
			s32 bits;
			memcpy(&bits, &nl[i], 4);
			u32 v = 0;
			lastlit = bits > 0;
			if (lastlit)
			{
				c += ucost[i];
				if (idx[i] > 309)
				{
					const u32 a = table + ((u32)idx[i] << 2);
					v = nl_ok(a, seg) ? *NL_PTR(a) : slow(a);
					c++;
				}
			}
			o[i * 8 + 7] = v;
			lastofs = v;
		}
		used += c;
		total += n;
		o += n * 8;
	}
	while (!fin && !stop && total < room && (s32)used <= cyc);

	if (!total)
		return NL_NONE;

	// The SH4 state of the last vertex, as the loop leaves it.
	const u32 i = ln - 1;
	memcpy(&f[0], NL_PTR(last + 24), 8);
	f[2] = vi[i];
	memcpy(&f[3], &lastofs, 4);
	if (fin)
	{
		f[4] = vw[i];
		f[5] = vx[i] * iw[i];
	}
	else
		memcpy(&f[4], NL_PTR(cur), 8);
	f[6] = vy[i] * iw[i];
	f[7] = iw[i];
	f[11] = NL_FMA(0.0f, nl[i], nh[i]);
	g[0] = lastlit ? (u32)idx[i] << 2 : r0;
	if (lastlit)
		*s.ul = (u32)idx[i];
	else
		memcpy(s.ul, &f[15], 4);
	g[7] = pcw[i];
	g[1] = last + 24;
	g[3] = r3;
	g[4] = r4;
	g[5] += total * 32;
	g[14] = fin ? cur : cur + 8;
	// The store queues hold the last two records; r6 is the last one's address.
	g[6] = r6;
	for (u32 k = total > 1 ? 2 : 1; k--;)
		memcpy(&sq[((r6 - k * 32) & 0x20) >> 2], o - (k + 1) * 8, 32);
	*s.t = fin;
	*done = total;
	return (used << 2) | (fin ? NL_RTS : NL_HEAD);
#undef NL_PTR
}
