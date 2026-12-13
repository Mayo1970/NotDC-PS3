#pragma once

// Page-fault fastmem probe: can a JIT load that faults be patched and resumed? NotDC.cfg [ps3] fmprobe:
// 0 off (default), 1 run once at the next boot (it sets itself back to 0). Results: fmprobe.log.
void ps3_fmprobe();
