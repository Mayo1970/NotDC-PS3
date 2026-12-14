#pragma once
// Row "SH4 MMU" (plan section 7, bundle 20, P38): the interpreter with the full SH4 MMU, sh4_mmu_int.cpp; row "SH4 MMU
// Engine" JIT: the same MMU on the JIT, sh4_mmu_jit.cpp.
#include "types.h"

extern bool g_disc_wince;       // dc.cpp: the disc's IP.BIN names Windows CE
extern bool g_fullmmu_active;   // this boot runs the full MMU (on the interpreter, or on the JIT with g_jit_mmu)
extern bool g_jit_mmu;          // this boot runs it on the JIT
extern bool g_mmu_fast;         // row MMU Model FAST this boot, on either engine
extern bool g_jmmu_bcache, g_jmmu_sq;   // rows MMU Block Cache and MMU SQ Stores, set before jmmu_select
extern bool g_jmmu_pref, g_jmmu_asidjtc;   // rows MMU Pref JIT and MMU ASID JTC (FAST only), set the same way

// After each reset, before the CPU runs: the row and the disc pick the engine of this boot.
void sh4_fullmmu_select();
void Sh4_int_Run_Mmu();

// sh4_mmu_jit.cpp: ldtlb wrote a UTLB entry (a no-op without g_jit_mmu). The JIT's slow paths see the other writes
// that change a translation: PTEH, MMUCR and the TLB arrays.
void jmmu_utlb_changed(u32 entry);
// MMU Model FAST replaced a translation or flushed its table (a no-op without g_jit_mmu).
void jmmu_fast_changed();
// The JIT is the menu's engine, so it can run this boot; the choice of this boot.
bool jmmu_can_run();
void jmmu_select(bool on);

// sh4_mmu_int.cpp's side of the JIT form. The translations return 0 or the exception code (TEA and PTEH set); ent is the
// UTLB entry used, -1 for an untranslated address. jx_ifb and jx_take: 1 = the exception is taken.
u32 jx_data_xlat(u32 va, u32 size, u32 write, u32* pa, int* ent);
u32 jx_fetch(u32 va, u32* pa);
u32 jx_ifb(u32 op, u32 epc, u32 slot);
u32 jx_take(u32 epc, u32 code);
bool jx_fpu_op(u32 op);
void jx_stats_print();
// MMU Model FAST: a write that flushes its table (MMUCR.TI, a TLB array). v: a 32-bit write's value, else 0.
void jx_fast_after_write(u32 pa, u32 v);
// Row MMU Pref JIT: a block's pref, 0 or the exception code. The halfword at a virtual address for a log, no exception.
u32 jx_pref(u32 dest);
bool jx_peek16(u32 va, u16& v);
// Row JIT D3D LOOPS: where a pref to dest goes when jx_pref's fast path takes it, else ~0.
u32 jx_sq_phys(u32 dest);
// Row JIT WAIT RULE MMU: va's physical address with no exception, or ~0. acc: 0 read, 1 write, 2 fetch. A page needs
// MMU Model FAST.
u32 jx_wait_phys(u32 va, u32 acc);
