#pragma once
// PAGE FAULT's tables, without system calls: misc/pfmem_check runs them on the PC.

#define PF_BLOCKS 32768
#define PF_SET    8192   // a power of 2, filled to half

// A block's code: hot is its entry, [cold, end) its cold paths. A cold path starts with two data words, its access's
// address and key; its entry follows them. No instruction the JIT emits looks like a code address.
struct PfBlock { u32 hot, cold, end; };

struct PfTab
{
	u32 n;          // blocks, in the order of hot (the cache fills upward)
	bool stale;     // the cache was cleared: n restarts at the next block, as the block that cleared it still runs
	u32 learned;
	PfBlock b[PF_BLOCKS];
	u32 set[PF_SET];
};

static inline bool pf_room(const PfTab& t) { return t.stale || t.n < PF_BLOCKS; }

static inline void pf_block(PfTab& t, u32 hot, u32 cold, u32 end)
{
	if (t.stale)
	{
		t.stale = false;
		t.n = 0;
	}
	if (t.n < PF_BLOCKS)
		t.b[t.n++] = PfBlock{ hot, cold, end };
}

// The slot of key, or the empty one where it goes.
static inline u32 pf_slot(const PfTab& t, u32 key)
{
	u32 h = (key * 0x9E3779B1u) >> 19;
	while (t.set[h] && t.set[h] != key)
		h = (h + 1) & (PF_SET - 1);
	return h;
}

static inline bool pf_known(const PfTab& t, u32 key) { return key && t.set[pf_slot(t, key)] == key; }

static inline void pf_learn(PfTab& t, u32 key)
{
	const u32 h = pf_slot(t, key);
	if (!key || t.set[h] || t.learned >= PF_SET / 2)
		return;
	t.set[h] = key;
	t.learned++;
}

// The data words of the cold path for the access at pc, or 0. base: where address 0 is (0 on the PS3). A pair's second
// word has no cold path of its own, so pc - 4 counts too, after pc.
static inline const u32* pf_find(const PfTab& t, u32 pc, uintptr_t base)
{
	u32 lo = 0, hi = t.n;
	while (lo < hi)
	{
		const u32 mid = (lo + hi) / 2;
		if (t.b[mid].hot <= pc)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (!lo)
		return 0;
	const PfBlock& k = t.b[lo - 1];
	const u32* const end = (const u32*)(base + k.end);
	const u32* pair = 0;
	for (const u32* p = (const u32*)(base + k.cold); p + 2 < end; p++)
	{
		if (*p == pc)
			return p;
		if (*p == pc - 4)
			pair = p;
	}
	return pair;
}
