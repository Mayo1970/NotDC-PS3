#pragma once
// Row JIT Fastmem PAGE FAULT: SH4 RAM at its 4 mirrors in a host window with nothing else mapped. A JIT access to any
// other address faults once: the handler branches it to its cold path, and later compiles check the address there.
#include "types.h"

#define PF_WINDOW 0x20000000u   // the window holds the SH4 address without its region bits

// Opens the window (no memory yet). From main() at NotDC's start: by EmuMain the only address that fits is taken.
bool ps3_pfmem_open();
// SH4 RAM inside the window, zeroed. False: nothing is left open, and the caller allocates RAM the old way.
bool ps3_pfmem_reserve(u32 size, u8** ram);
void ps3_pfmem_release();
u32 ps3_pfmem_window();                 // 0: off

// SH4 thread only. A key is an op's pc, + 1 for a write.
bool ps3_pfmem_room();                  // one more block with unchecked accesses fits the table
bool ps3_pfmem_known(u32 key);          // that op faulted before
void ps3_pfmem_block(const void* hot, const u32* cold, const u32* end);
void ps3_pfmem_clear();                 // the code cache was cleared
void ps3_pfmem_stats(u32* faults, u32* learned);
