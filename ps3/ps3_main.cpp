// PS3 entry point, UDP log sink and os_* platform callbacks.
#include "types.h"
#include "stdclass.h"
#include "ps3_log.h"
#include "ps3_execmem.h"
#include "ps3_fmprobe.h"
#include "ps3_pfmem.h"
#include "ps3_jitmem.h"
#include "ps3_menu.h"
#include "ps3_presets.h"
#include "ps3_phase.h"
#include "ps3_gdasync.h"
#include "config/config.h"
#include "plugins/plugin_manager.h"
#include "dc/sh4/sh4_registers.h"
#include "plugs/drkPvr/drkPvr.h"

#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <ppu-types.h>
#include <sys/process.h>
#include <sys/systime.h>
#include <sys/thread.h>
#include <sys/mutex.h>
#include <sys/file.h>
#include <sysutil/sysutil.h>
#include <sysmodule/sysmodule.h>
#include <net/net.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "ps3_timebase.h"

// 1 MB main thread stack: the SH4 interpreter and plugin init nest deep.
SYS_PROCESS_PARAM(1001, 0x100000);

#ifndef PS3_LOG_IP
#define PS3_LOG_IP "192.168.178.99"
#endif
#define PS3_LOG_PORT 18194

// Bring-up: JIT block-entry counter, bumped by generated code (DebugLoop only).
extern "C" volatile u32 g_jit_blocks_entered;

// Data root; BIOS lives in data/, nullDC.cfg at the top.
#define PS3_DATA_ROOT "/dev_hdd0/data/NotDC/"
// The running file when argv[0] is no path. G15 Close Game starts the plain RELOAD.SELF in its folder: the spawn
// does not start the NPDRM EBOOT.BIN of a PKG.
#define PS3_SELF_PATH "/dev_hdd0/game/NOTDC0000/USRDIR/EBOOT.BIN"

uint64_t ps3_timebase_hz = 79800000u;

static int ps3_log_socket = -1;
static struct sockaddr_in ps3_log_addr;
static sys_mutex_t ps3_log_mutex;
static bool ps3_log_mutex_ok;
// 1 = XMB exit, 2 = G15 Close Game. One variable: each static costs a TOC entry.
static volatile int ps3_exit_requested;
static volatile int ps3_monitor_quit;
static sys_ppu_thread_t ps3_monitor_tid;

// The disc image picked in the menu; os_GetFile() and nullDC.cpp read it.
char selectedFilePath[512];
// The menu's Start UDP Listener row (Advanced mode). Not saved: each boot starts with the log off.
int g_udp_log;

extern int EmuMain(int argc, char* argv[]);
extern void ps3_input_init();
extern void ps3_input_term();
extern "C" void ps3_audio_init();
extern "C" void ps3_audio_term();
extern void ps3_audio_stats();
void ps3_cheats_load(const char* disc);   // ps3_cheats.cpp
void ps3_cheats_example(void);            // ps3_cheats.cpp
void mem_SaveFlashForced();               // dc/mem/sh4_mem.cpp

// No block manager without a JIT. nullDC.cpp calls this with C linkage, which
// clashes with blockmanager.h, so it lives here and not in ps3_nojit.cpp.
extern "C" void bm_Reset() {}

#define PS3_LOG_FILE PS3_DATA_ROOT "NotDC.log"
#define PS3_LOG_PREV PS3_DATA_ROOT "NotDC_prev.log"

// Write Log row: printf fills one buffer while the monitor thread writes the other to the HDD.
static struct
{
	char buf[2][64 * 1024];
	u32 len[2];
	u32 cur;
	u32 lost;
	s32 fd;
	int state;    // 0 = not opened yet, 1 = open, 2 = open failed
	bool ready;   // set after the cfg load; the boot lines wait in the buffer until then
} s_flog;

// Under ps3_log_mutex.
static void flog_put(const char* s, int len)
{
	if (s_flog.ready && !g_write_log_preset)
		return;
	const u32 c = s_flog.cur;
	if (s_flog.len[c] + len > sizeof(s_flog.buf[0]))
	{
		s_flog.lost += len;
		return;
	}
	memcpy(s_flog.buf[c] + s_flog.len[c], s, len);
	s_flog.len[c] += len;
}

// Monitor thread only. The HDD write runs outside the lock, so printf never waits on the disk.
static void flog_flush()
{
	if (!s_flog.ready || !ps3_log_mutex_ok)
		return;
	sysMutexLock(ps3_log_mutex, 0);
	const u32 c = s_flog.cur;
	s_flog.cur = c ^ 1;
	const u32 n = s_flog.len[c];
	const u32 lost = s_flog.lost;
	s_flog.lost = 0;
	sysMutexUnlock(ps3_log_mutex);
	s_flog.len[c] = 0;
	if (n == 0 || !g_write_log_preset)
		return;
	if (s_flog.state == 0)
	{
		// The last run's file stays: after a freeze the user may start NotDC again before sending it.
		sysLv2FsUnlink(PS3_LOG_PREV);
		sysLv2FsRename(PS3_LOG_FILE, PS3_LOG_PREV);
		s_flog.state = sysLv2FsOpen(PS3_LOG_FILE, SYS_O_WRONLY | SYS_O_CREAT | SYS_O_TRUNC, &s_flog.fd, 0666,
		                            NULL, 0) == 0 ? 1 : 2;
	}
	if (s_flog.state != 1)
		return;
	u64 w;
	sysLv2FsWrite(s_flog.fd, s_flog.buf[c], n, &w);
	if (lost)
	{
		char note[48];
		const int k = snprintf(note, sizeof(note), "[log] %u bytes lost\n", (unsigned)lost);
		sysLv2FsWrite(s_flog.fd, note, k, &w);
	}
	// A frozen PS3 is switched off: what the fsync wrote is on the disk.
	sysLv2FsFsync(s_flog.fd);
}

static void flog_close()
{
	flog_flush();
	if (s_flog.state == 1)
		sysLv2FsClose(s_flog.fd);
	s_flog.state = 2;
}

static void ps3_log_send(const char* buf, int len)
{
	if (g_udp_log && ps3_log_socket >= 0 && len > 0)
		sendto(ps3_log_socket, buf, len, 0, (struct sockaddr*)&ps3_log_addr, sizeof(ps3_log_addr));
	if (len > 0)
		flog_put(buf, len);
}

extern "C" int ps3_log_vprintf(const char* fmt, va_list ap)
{
	// static, not stack: deep call chains on HW overran the stack in xashPS3.
	// The mutex guards it because the monitor thread logs too.
	static char buf[2048];
	if (ps3_log_mutex_ok)
		sysMutexLock(ps3_log_mutex, 0);
	int len = vsnprintf(buf, sizeof(buf), fmt, ap);
	if (len > (int)sizeof(buf) - 1)
		len = sizeof(buf) - 1;
	ps3_log_send(buf, len);
	if (ps3_log_mutex_ok)
		sysMutexUnlock(ps3_log_mutex);
	return len;
}

extern "C" int ps3_log_printf(const char* fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	int len = ps3_log_vprintf(fmt, ap);
	va_end(ap);
	return len;
}

// stdout has no console on PS3, so the linker routes printf/puts/putchar here (--wrap).
extern "C" int __wrap_printf(const char* fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	int len = ps3_log_vprintf(fmt, ap);
	va_end(ap);
	return len;
}

extern "C" int __wrap_vprintf(const char* fmt, va_list ap)
{
	return ps3_log_vprintf(fmt, ap);
}

extern "C" int __wrap_puts(const char* s)
{
	return ps3_log_printf("%s\n", s);
}

extern "C" int __wrap_putchar(int c)
{
	char ch = (char)c;
	if (ps3_log_mutex_ok)
		sysMutexLock(ps3_log_mutex, 0);
	ps3_log_send(&ch, 1);
	if (ps3_log_mutex_ok)
		sysMutexUnlock(ps3_log_mutex);
	return c;
}

static void ps3_log_init()
{
	sys_mutex_attr_t attr;
	sysMutexAttrInitialize(attr);
	ps3_log_mutex_ok = (sysMutexCreate(&ps3_log_mutex, &attr) == 0);

	ps3_log_socket = socket(AF_INET, SOCK_DGRAM, 0);
	if (ps3_log_socket < 0)
		return;
	memset(&ps3_log_addr, 0, sizeof(ps3_log_addr));
	ps3_log_addr.sin_family = AF_INET;
	ps3_log_addr.sin_port = htons(PS3_LOG_PORT);
	ps3_log_addr.sin_addr.s_addr = inet_addr(PS3_LOG_IP);
}

// The front end polls this so an XMB exit closes the menu as well.
extern "C" int ps3_exit_pending()
{
	return ps3_exit_requested;
}

// G15 Close Game (way A): the XMB exit's stop, then main() starts this EBOOT.BIN again; the browser opens.
extern "C" void ps3_close_game()
{
	ps3_exit_requested = 2;
}

// flash_check: begin zone
// P12: the XMB's time zone plus its summer time, in seconds east of UTC. A value the system refuses counts as 0.
extern "C" int ps3_local_offset_seconds()
{
	s32 zone = 0, summer = 0;
	const s32 rz = sysUtilGetSystemParamInt(SYSUTIL_SYSTEMPARAM_ID_TIMEZONE, &zone);
	const s32 rs = sysUtilGetSystemParamInt(SYSUTIL_SYSTEMPARAM_ID_SUMMERTIME, &summer);
	printf("[rtc] PS3 time zone %d min (rc %08X), summer time %d (rc %08X)\n", (int)zone, (unsigned)rz, (int)summer,
	       (unsigned)rs);
	if (rz != 0 || zone < -12 * 60 || zone > 14 * 60)
		zone = 0;
	// Minutes; a system that answers 1 for "on" means one hour.
	if (summer == 1)
		summer = 60;
	if (rs != 0 || summer < 0 || summer > 120)
		summer = 0;
	return (zone + summer) * 60;
}
// flash_check: end zone

// XMB exit arrives here; only latch it, the emulator loop acts on it.
static void ps3_sysutil_cb(u64 status, u64 param, void* userdata)
{
	if (status == SYSUTIL_EXIT_GAME)
		ps3_exit_requested = 1;
}

// Separate thread so exit and heartbeat work even if the guest never reaches a vblank.
static void ps3_monitor_thread(void* arg)
{
	u32 ticks = 0;
	u32 last_vbl = 0;
	u32 last_blks = 0;
	u32 stop_ticks = 0;

	while (!ps3_monitor_quit)
	{
		sysUtilCheckCallback();

		if (ps3_exit_requested)
		{
			if (stop_ticks == 0)
			{
				// sh4_cpu is still all-zero while the front end runs.
				printf("[ps3] XMB exit requested, stopping SH4 (close game %d)\n", ps3_exit_requested == 2);
				if (sh4_cpu.Stop)
					sh4_cpu.Stop();
			}
			// A stuck core (die() loops forever) never returns; an unanswered exit crashes the console.
			// G15: Close Game also ends at the XMB here; a stuck core is no state to start NotDC again from.
			else if (stop_ticks >= 30)
			{
				// P85: the settings the BIOS saved survive this exit.
				if (g_exit_save_preset)
					mem_SaveFlashForced();
				printf("[ps3] SH4 did not stop in 3 s, forcing process exit\n");
				flog_close();
				sysProcessExit(0);
			}
			stop_ticks++;
		}

		// Unlocked reads of emulator state: diagnostic only, a torn value is harmless.
		if (++ticks % 10 == 0)
		{
			u32 vbl = spg_VblankCountTotal;
			unsigned ph = g_sh4_phase;
			if (ph >= PH_PHASE_COUNT)
				ph = PH_GUEST;
			unsigned rph = g_rend_phase;
			if (rph >= PH_PHASE_COUNT)
				rph = PH_IDLE;
			u32 blks = g_jit_blocks_entered;
			printf("[hb] t=%us pc=%08X vbl=%u (+%u) blk=%u (+%u) phase=%s seq=%u rend=%s seq=%u\n",
			       ticks / 10, (u32)next_pc,
			       vbl, vbl - last_vbl, blks, blks - last_blks,
			       g_sh4_phase_name[ph], (unsigned)g_sh4_phase_seq,
			       g_sh4_phase_name[rph], (unsigned)g_rend_phase_seq);
			last_vbl = vbl;
			last_blks = blks;
			ps3_audio_stats();
		}
		if (ticks % 10 == 0 || s_flog.len[s_flog.cur] > sizeof(s_flog.buf[0]) / 2)
			flog_flush();

		usleep(100 * 1000);
	}
	flog_close();
	sysThreadExit(0);
}

// Largest single malloc that succeeds; the real heap ceiling differs per firmware.
static size_t ps3_largest_block()
{
	size_t lo = 0, hi = 256u * 1024u * 1024u, best = 0;
	for (int i = 0; i < 28 && lo < hi; i++)
	{
		size_t mid = lo + (hi - lo) / 2;
		void* p = malloc(mid);
		if (p)
		{
			free(p);
			best = mid;
			lo = mid + 1;
		}
		else
			hi = mid;
	}
	return best;
}

int os_GetFile(char* szFileName, char* szParse, u32 flags)
{
	size_t len = strlen(selectedFilePath);
	if (len == 0)
		return false;
	// .elf files boot through elf_loader, never through the disc plugin.
	if (len > 4 && strcasecmp(selectedFilePath + len - 4, ".elf") == 0)
		return false;
	strcpy(szFileName, selectedFilePath);
	return true;
}

double os_GetSeconds()
{
	// Delta from the first call: the absolute timebase loses precision as a double.
	static u64 t0 = 0;
	u64 now = gettime();
	if (t0 == 0)
		t0 = now;
	return (double)(now - t0) / (double)ps3_timebase_hz;
}

int os_msgbox(const wchar* text, unsigned int type)
{
	printf("OS_MSGBOX: %s\n", text);
	return 0;
}

int main(int argc, char* argv[])
{
	const char* run = (argc > 0 && argv[0] && argv[0][0] == '/') ? argv[0] : PS3_SELF_PATH;
	char self[256];
	snprintf(self, sizeof(self), "%.*sRELOAD.SELF", (int)(strrchr(run, '/') + 1 - run), run);
	sysUtilRegisterCallback(SYSUTIL_EVENT_SLOT0, ps3_sysutil_cb, NULL);

	// The net module must be loaded before netInitialize() (ioQuake3-PS3, xashPS3).
	sysModuleLoad(SYSMODULE_NET);
	int net_ret = netInitialize();
	ps3_log_init();

	ps3_timebase_hz = sysGetTimebaseFrequency();

	printf("[ps3] NotDC " __DATE__ " " __TIME__ " %s, Close Game starts %s\n", run, self);
	printf("[ps3] netInitialize=%d timebase=%llu Hz sizeof(void*)=%u\n",
	       net_ret, (unsigned long long)ps3_timebase_hz, (unsigned)sizeof(void*));
	printf("[ps3] largest free block at boot: %u KB\n", (unsigned)(ps3_largest_block() / 1024));

	mkdir("/dev_hdd0/data", 0777);
	mkdir(PS3_DATA_ROOT, 0777);
	mkdir(PS3_DATA_ROOT "data", 0777);
	ps3_cheats_example();
	SetApplicationPath(PS3_DATA_ROOT);

	s32 trc = sysThreadCreate(&ps3_monitor_tid, ps3_monitor_thread, NULL, 1500, 0x10000,
	                          THREAD_JOINABLE, (char*)"nulldc_monitor");
	if (trc != 0)
		printf("[ps3] monitor thread create failed: 0x%08X\n", (unsigned)trc);

	ps3_input_init();
	ps3_audio_init();

	// The front end needs the settings before EmuMain opens the cfg itself.
	int rv = 0;
	if (!cfgOpen())
		printf("[ps3] cfgOpen failed, using built-in defaults\n");
	ps3_presets_load();
	s_flog.ready = true;
	ps3_jit_selftest();
	ps3_execmem_probe();
	ps3_fmprobe();
	if (g_jit_fastmem_preset == 2)
		ps3_pfmem_open();

	if (!ps3_menu_run())
	{
		printf("[ps3] front end quit, exiting to XMB\n");
		goto shutdown;
	}

	// P36: the picked image's cheat file, when the Cheats row is on.
	ps3_cheats_load(selectedFilePath);
	{
		char* av[] = { (char*)"nulldc", NULL };
		rv = EmuMain(1, av);
	}
	printf("[ps3] EmuMain returned %d, exiting to XMB\n", rv);
	// P3: no disc read may run while exit() closes the image file.
	gda_stop();

shutdown:

	// Plugin term may not run on XMB exit; ps3_audio_term() is safe to call twice.
	ps3_audio_term();
	ps3_input_term();

	if (trc == 0)
	{
		u64 thread_rv;
		ps3_monitor_quit = 1;
		sysThreadJoin(ps3_monitor_tid, &thread_rv);
	}

	if (ps3_log_socket >= 0)
		close(ps3_log_socket);
	// No netDeinitialize(): it froze shutdown on HW in xashPS3.
	sysUtilUnregisterCallback(SYSUTIL_EVENT_SLOT0);
	// G15: the PS3 ends this process and starts the file again; the call returns only on an error.
	if (ps3_exit_requested == 2)
		sysProcessExitSpawn2(self, NULL, NULL, NULL, 0, 1001, SYS_PROCESS_SPAWN_STACK_SIZE_1M);
	return 0;
}

// Phase marker storage (ps3_phase.h). Written by the SH4 thread, read by the
// monitor thread; both are plain word accesses, so no lock is needed.
extern "C" {
volatile unsigned g_sh4_phase      = PH_GUEST;
volatile unsigned g_sh4_phase_seq  = 0;
volatile unsigned g_rend_phase     = PH_IDLE;
volatile unsigned g_rend_phase_seq = 0;
const char* const g_sh4_phase_name[PH_PHASE_COUNT] = {
	"guest", "decode", "render", "beginframe", "draw",
	"endframe", "rtt", "readback", "tex", "vblank",
	"idle", "tadecode", "present"
};
}
