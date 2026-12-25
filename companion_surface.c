// Companion Surface: a control-surface driver for Waves eMotion LV1 that Bitfocus
// Companion talks to over IP.
//
// eMotion's WCMixerCore::LoadSurfaceDrivers loads every Modules\*Control.dll and talks
// to it through a plain C API (WMSD_*, interface version 6). This driver keeps one
// controller alive, takes text commands over TCP (see "IP control server") and runs
// them through the host callbacks eMotion hands to CreateControllerForType; every
// control change eMotion displays is sent back to the connected clients.
//
// ABI (from MIDI_Control.dll, v17):
//   int   WMSD_QueryInterfaceVersion(void)            -> 6
//   int   WMSD_GetAvailableControllerInfo(char *info) char[128] @0/@0x80/@0x100, flag @0x200 -> 0
//         (the Mac passes the bundle path at +0x202; info is 0x602 bytes there)
//   int   WMSD_TestControllerForType(...)             -> 0 (no hardware auto-detected)
//   void *WMSD_CreateControllerForType(a, b, c, d, e, f)  returns the controller object
//   int   WMSD_<other>(controller, ...)               forward to the controller, return 0
//
// Log: C:\Users\Public\companion_surface.log, on the Mac /Users/Shared/Companion Surface/
// companion_surface.log (verbose protocol capture with [log] debug=1).
//
// Windows: Modules\CompanionSurface_Control.dll. macOS: Modules/CompanionSurface_Control.bundle,
// the same source over cs_posix.h (eMotion's structs and calls are the same on both).

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include "cs_posix.h"
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread/qos.h>
#include <sys/time.h>
#endif
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// sscanf_s needs the size after every %s / %[ buffer; POSIX sscanf must not get it.
#ifdef _WIN32
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "user32.lib")
#define CS_SZ(n) , (unsigned)(n)
#define LOG_PATH "C:\\Users\\Public\\companion_surface.log"
#define LOG_OLD_PATH "C:\\Users\\Public\\companion_surface.old.log"
#define CMD_PATH "C:\\Users\\Public\\wmsd_cmd.txt"
#define EXPORT __declspec(dllexport)
#else
#define CS_SZ(n)
// Settings, lock images and the log: a folder every user may write (eMotion runs as the user).
#define CS_SHARED_DIR "/Users/Shared/Companion Surface"
#define LOG_PATH CS_SHARED_DIR "/companion_surface.log"
#define LOG_OLD_PATH CS_SHARED_DIR "/companion_surface.old.log"
#define CMD_PATH CS_SHARED_DIR "/wmsd_cmd.txt"
#define EXPORT __attribute__((visibility("default")))
#endif
#define CS_VERSION "0.1.35"
#define CS_SURFACE 30 // our id in eMotion's InterMapper (unused by Waves surfaces)
#define MAX_DUMPS_PER_FN 40

static CRITICAL_SECTION g_lock;
static void run_commands(void);
static void remember_template(const uint8_t *m);
static uint8_t g_controller[4096]; // opaque handle we hand to eMotion
static void *g_core;                 // Create arg b: WCMixerCore*
static void **g_api;                 // -> g_apiCopy once Create ran (c[0] = SetMixerControl thunk)
static void *g_apiCopy[7];           // copy of Create arg c (which is on eMotion's stack)
static int g_debug;                  // verbose protocol capture (ini [log] debug=1)
static int g_research;               // research commands without the verbose log (ini [log] research=1)
static volatile LONG g_patchVer = 1;   // + 1 when the patch, a name, a colour or an insert plugin changes: "patchver"
static volatile LONG g_assignDirty;  // routes / assignments changed: "sig assignmentsChanged []" on the heartbeat

static void net_init(void);
static void net_start(void);
static void net_stop(void);
static void net_drain(void);
static void net_reply(unsigned client, const char *fmt, ...);
static void net_broadcast(const char *fmt, ...);

// Qt side (companion_surface_qt.cpp): tile icon in the Controls panel and the settings window.
void cs_qt_start(void);
void cs_qt_stop(void);
void cs_qt_show_config(void);
void cs_qt_command(const char *cmd, unsigned client);
void cs_qt_userkey(int surface, int slot, int down, unsigned client);
void cs_qt_appinfo(unsigned client);
void cs_qt_session(unsigned client);
void cs_qt_page(unsigned client);
void cs_qt_modes(int op, int a, int b, unsigned client);
void cs_qt_modes_event(int mapper, int control, int type, double value, unsigned client);
void cs_qt_ukdata(unsigned client);
static void net_broadcast_level(int which, int level, const char *line, size_t n);
static intptr_t meters_register(int tt, int track, unsigned long long mask);
static void meters_on_batch(const uint8_t *param);
static void rot_touch(const uint8_t *m);
static void rot_tick(void);
static void assign_tick(void);
static void layout_from_message(const uint8_t *m);
static void modes_from_state(int view, const uint8_t *data, size_t size);
static void pan_from_ctl(const uint8_t *m);
static void pan_tick(void);
static void aux_probe_tick(void);
static void ctl_text(const uint8_t *ctl, char *out, size_t cap);
#ifdef _WIN32
static void aux_code_start(void);
#endif
void cs_pan_set_rot(int tt, int track, int aux, double deg);
const char *cs_ini_path(void);

// Distinct WSMixerParam ids seen in MixerParamWasChanged (+0x28), with counts.
#define MAX_IDS 256
static uint32_t g_ids[MAX_IDS];
static LONG g_idCount[MAX_IDS];
static int g_nIds;

// The log stays open with a 64 KB buffer: opening the file for every line stalled eMotion's GUI
// thread in verbose mode (hundreds of lines a second while a knob moves). Flushed by log_flush()
// on the heartbeat and on unload; over 20 MB it is moved to companion_surface.old.log.
#define LOG_MAX_BYTES (20L * 1024 * 1024)
static FILE *g_logFile;
static ULONGLONG g_logFlushed;

static void log_open_locked(void)
{
	if (g_logFile)
		return;
#ifdef _WIN32
	WIN32_FILE_ATTRIBUTE_DATA fa;
	if (GetFileAttributesExA(LOG_PATH, GetFileExInfoStandard, &fa) && (fa.nFileSizeHigh || fa.nFileSizeLow > LOG_MAX_BYTES))
		MoveFileExA(LOG_PATH, LOG_OLD_PATH, MOVEFILE_REPLACE_EXISTING);
#else
	CreateDirectoryA(CS_SHARED_DIR, NULL);
	struct stat st;
	if (stat(LOG_PATH, &st) == 0 && st.st_size > LOG_MAX_BYTES)
		rename(LOG_PATH, LOG_OLD_PATH);
#endif
	if (fopen_s(&g_logFile, LOG_PATH, "a") != 0)
		g_logFile = NULL;
	else
		setvbuf(g_logFile, NULL, _IOFBF, 64 * 1024);
}

static void probe_log(const char *fmt, ...);

/** The log for the C++ side (companion_surface_macmodes.cpp). */
void probe_log_c(const char *fmt, ...)
{
	char line[1024];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof line, fmt, ap);
	va_end(ap);
	probe_log("%s", line);
}

static void probe_log(const char *fmt, ...)
{
	EnterCriticalSection(&g_lock);
	log_open_locked();
	if (g_logFile) {
#ifdef _WIN32
		SYSTEMTIME t;
		GetLocalTime(&t);
		fprintf(g_logFile, "%02d:%02d:%02d.%03d [%5lu] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentThreadId());
#else
		struct timeval tv;
		gettimeofday(&tv, NULL);
		struct tm t;
		localtime_r(&tv.tv_sec, &t);
		fprintf(g_logFile, "%02d:%02d:%02d.%03d [%5u] ", t.tm_hour, t.tm_min, t.tm_sec, (int)(tv.tv_usec / 1000),
			(unsigned)pthread_mach_thread_np(pthread_self()));
#endif
		va_list ap;
		va_start(ap, fmt);
		vfprintf(g_logFile, fmt, ap);
		va_end(ap);
		fputc('\n', g_logFile);
		// Written at once while starting and with the verbose log: a crash then leaves its trace.
		static int lines;
		if (g_debug || ++lines < 300)
			fflush(g_logFile);
		if (ftell(g_logFile) > LOG_MAX_BYTES) { // start a new file
			fclose(g_logFile);
			g_logFile = NULL;
		}
	}
	LeaveCriticalSection(&g_lock);
}

/** Write the buffered log out (at most every 250 ms unless forced). */
static void log_flush(int force)
{
	const ULONGLONG now = GetTickCount64();
	if (!force && now - g_logFlushed < 250)
		return;
	g_logFlushed = now;
	EnterCriticalSection(&g_lock);
	if (g_logFile)
		fflush(g_logFile);
	LeaveCriticalSection(&g_lock);
}

static int readable(const void *p, size_t n)
{
#ifndef _WIN32
	if (!p || (uintptr_t)p < 0x10000)
		return 0;
	mach_vm_address_t addr = (mach_vm_address_t)(uintptr_t)p;
	mach_vm_size_t size = 0;
	vm_region_basic_info_data_64_t info;
	mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
	mach_port_t object = MACH_PORT_NULL;
	if (mach_vm_region(mach_task_self(), &addr, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &count, &object) != KERN_SUCCESS)
		return 0;
	if (addr > (uintptr_t)p || !(info.protection & VM_PROT_READ))
		return 0;
	return (uintptr_t)p + n <= addr + size;
#else
	MEMORY_BASIC_INFORMATION mbi;
	if (!p || (uintptr_t)p < 0x10000 || !VirtualQuery(p, &mbi, sizeof mbi))
		return 0;
	if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
		return 0;
	if (!(mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)))
		return 0;
	return (uintptr_t)p + n <= (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
#endif
}

// "MixerCoreSG.dll+0x1234" for addresses inside a loaded image, else "".
static void where(const void *p, char *out, size_t n)
{
	out[0] = 0;
#ifndef _WIN32
	Dl_info di;
	if (!p || !dladdr(p, &di) || !di.dli_fname || !di.dli_fbase)
		return;
	const char *file = strrchr(di.dli_fname, '/');
	snprintf(out, n, "%s+0x%llx", file ? file + 1 : di.dli_fname, (unsigned long long)((uintptr_t)p - (uintptr_t)di.dli_fbase));
#else
	HMODULE m = NULL;
	if (!p || !GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				      (LPCSTR)p, &m))
		return;
	char path[MAX_PATH];
	if (!GetModuleFileNameA(m, path, MAX_PATH))
		return;
	const char *base = strrchr(path, '\\');
	snprintf(out, n, "%s+0x%llx", base ? base + 1 : path, (unsigned long long)((uintptr_t)p - (uintptr_t)m));
#endif
}

static void dump(const char *label, const void *p, size_t n)
{
	char w[MAX_PATH + 32];
	where(p, w, sizeof w);
	if (w[0]) {
		probe_log("  %s = %p  [%s]", label, p, w);
		// Code/data inside an image: if it looks like a table of pointers, resolve them.
		if (readable(p, 8 * 8)) {
			for (int i = 0; i < 8; i++) {
				const void *q = ((const void *const *)p)[i];
				char wq[MAX_PATH + 32];
				where(q, wq, sizeof wq);
				if (wq[0])
					probe_log("    [%d] %p  [%s]", i, q, wq);
			}
		}
		return;
	}
	if (!readable(p, n)) {
		probe_log("  %s = %p", label, p);
		return;
	}
	probe_log("  %s = %p  (dump %zu bytes)", label, p, n);
	const uint8_t *b = (const uint8_t *)p;
	for (size_t off = 0; off < n; off += 16) {
		char hex[64] = {0}, asc[20] = {0};
		for (size_t i = 0; i < 16; i++) {
			sprintf_s(hex + i * 3, 4, "%02x ", b[off + i]);
			asc[i] = (b[off + i] >= 32 && b[off + i] < 127) ? (char)b[off + i] : '.';
		}
		probe_log("    +%03zx  %s %s", off, hex, asc);
	}
	// Pointers stored in the struct that land inside an image (callbacks, vtables).
	for (size_t i = 0; i + 8 <= n; i += 8) {
		const void *q = *(const void *const *)(b + i);
		char wq[MAX_PATH + 32];
		where(q, wq, sizeof wq);
		if (wq[0])
			probe_log("    +%03zx -> %p  [%s]", i, q, wq);
	}
}

#ifndef _WIN32
__attribute__((constructor)) static void cs_load(void)
{
	InitializeCriticalSection(&g_lock);
	net_init();
	char exe[MAX_PATH] = {0};
	uint32_t size = sizeof exe;
	_NSGetExecutablePath(exe, &size);
	probe_log("=== Companion Surface %s loaded in %s", CS_VERSION, exe);
}

__attribute__((destructor)) static void cs_unload(void)
{
	probe_log("unloading");
	EnterCriticalSection(&g_lock);
	if (g_logFile) {
		fclose(g_logFile);
		g_logFile = NULL;
	}
	LeaveCriticalSection(&g_lock);
}
#else
BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
	(void)inst;
	(void)reserved;
	if (reason == DLL_PROCESS_ATTACH) {
		InitializeCriticalSection(&g_lock);
		net_init();
		char exe[MAX_PATH] = {0};
		GetModuleFileNameA(NULL, exe, MAX_PATH);
		probe_log("=== Companion Surface %s loaded in %s", CS_VERSION, exe);
	} else if (reason == DLL_PROCESS_DETACH) {
		probe_log("DllMain PROCESS_DETACH");
		EnterCriticalSection(&g_lock);
		if (g_logFile) {
			fclose(g_logFile);
			g_logFile = NULL;
		}
		LeaveCriticalSection(&g_lock);
	}
	return TRUE;
}
#endif

EXPORT int WMSD_QueryInterfaceVersion(void)
{
	probe_log("WMSD_QueryInterfaceVersion -> 6");
	return 6;
}

/** 0 = ok: eMotion on the Mac drops a driver that returns anything else (on Windows a void
 *  function only got through because strcpy_s left 0 in the return register). */
EXPORT int WMSD_GetAvailableControllerInfo(char *info)
{
	probe_log("WMSD_GetAvailableControllerInfo(info=%p)", (void *)info);
	if (!info)
		return -1;
	strcpy_s(info + 0x000, 0x80, "Companion Surface");
	strcpy_s(info + 0x080, 0x80, "Surface");
	strcpy_s(info + 0x100, 0x80, "Companion Surface");
	info[0x200] = 1;
	return 0;
}

EXPORT int WMSD_TestControllerForType(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d)
{
	probe_log("WMSD_TestControllerForType(%p, %p, %p, %p) -> 0", (void *)a, (void *)b, (void *)c, (void *)d);
	return 0;
}

/** The driver runs inside eMotion during shows: its own workers (scans, knob search, updates) give way
 *  to everything else. background = 1: also low memory / I/O priority (Windows background mode). */
void cs_thread_low(int background)
{
#ifdef _WIN32
	if (!background || !SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN))
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#else
	pthread_set_qos_class_self_np(background ? QOS_CLASS_BACKGROUND : QOS_CLASS_UTILITY, 0);
#endif
}

/* eMotion's topology (create arg e): {i32 count, FourCC tag} per track type, e.g. 80 'MCCH' (inputs),
 * then 'MCGR', 'MCAU' (FX, track type 2)... The FX count numbers the Monitor buses in eMotion's combined
 * aux index up to 17.3 (see aux_mon_base). Kept as copies: e is not ours. */
static int g_topoFx = -1, g_topoMon = -1;
static int g_monFixed = -1; // Monitors start at this fixed aux index; 0 = after the FX buses (17.3); -1 = not known yet
static char g_monHow[48] = "";
static int g_auxProbed;     // eMotion answered where Monitors start: 1, -n = tries so far (aux_probe_tick)

static void topo_read(const uint8_t *e)
{
	if (!readable(e, 26 * 8))
		return;
	const int32_t fx = *(const int32_t *)(e + 2 * 8), mon = *(const int32_t *)(e + 25 * 8);
	if (memcmp(e + 2 * 8 + 4, "UACM", 4) == 0 && fx >= 0 && fx <= 64)
		g_topoFx = fx;
	if (mon >= 0 && mon <= 64)
		g_topoMon = mon;
	g_monFixed = -1; // a (re)created surface: find out again how this eMotion numbers its auxes
	g_auxProbed = 0;
	probe_log("topology: %d FX, %d Monitors ('%.4s')", g_topoFx, g_topoMon, (const char *)(e + 25 * 8 + 4));
}

EXPORT void *WMSD_CreateControllerForType(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f)
{
	probe_log("WMSD_CreateControllerForType -> controller %p", (void *)g_controller);
	dump("a", (void *)a, 256);
	dump("b", (void *)b, 256);
	dump("c", (void *)c, 256);
	dump("d", (void *)d, 64);
	dump("e", (void *)e, 128);
	dump("f", (void *)f, 128);
	// c lives on the caller's stack: copy the 7 host callbacks now, never keep the pointer.
	g_core = (void *)b;
	topo_read((const uint8_t *)e);
#ifdef _WIN32
	aux_code_start();
#endif
	if (readable((void *)c, 7 * sizeof(void *))) {
		memcpy(g_apiCopy, (void *)c, sizeof g_apiCopy);
		g_api = g_apiCopy;
		for (int i = 0; i < 7; i++) {
			char w[MAX_PATH + 32];
			where(g_apiCopy[i], w, sizeof w);
			probe_log("  api[%d] = %p [%s]", i, g_apiCopy[i], w);
		}
	}
	net_start();
	cs_qt_start();
	return g_controller;
}

EXPORT intptr_t WMSD_DestroyController(uintptr_t ctl, uintptr_t b, uintptr_t c, uintptr_t d)
{
	(void)b;
	(void)c;
	(void)d;
	probe_log("WMSD_DestroyController(ctl=%p)", (void *)ctl);
	cs_qt_stop();
	net_stop();
	g_api = NULL; // eMotion is tearing the surface down: no more host calls
	return 0;
}

// Controller entry points: arg 1 is our controller; log + dump what follows.
#define PROBE(name)                                                                                        \
	EXPORT intptr_t name(uintptr_t ctl, uintptr_t b, uintptr_t c, uintptr_t d)                             \
	{                                                                                                      \
		static volatile LONG calls = 0;                                                                    \
		LONG n = InterlockedIncrement(&calls);                                                             \
		if (n <= MAX_DUMPS_PER_FN) {                                                                       \
			probe_log(#name " #%ld (ctl=%p, %p, %p, %p)", n, (void *)ctl, (void *)b, (void *)c, (void *)d); \
			dump("arg2", (void *)b, 64);                                                                    \
			dump("arg3", (void *)c, 64);                                                                    \
		} else if (n % 500 == 0) {                                                                         \
			probe_log(#name " call #%ld", n);                                                              \
		}                                                                                                  \
		return 0;                                                                                          \
	}

PROBE(WMSD_InitControllerForType)
PROBE(WMSD_GetTypeForController)
PROBE(WMSD_IdentifyController)
EXPORT intptr_t WMSD_ShowConfigWindow(uintptr_t ctl, uintptr_t b, uintptr_t c, uintptr_t d)
{
	(void)ctl;
	(void)b;
	(void)c;
	(void)d;
	cs_qt_show_config(); // the gear button on our tile
	return 0;
}
PROBE(WMSD_LockConfigWindow)
PROBE(WMSD_UnlockConfigWindow)
PROBE(WMSD_GetPreset)
PROBE(WMSD_SetPreset)

// Dump a struct and one level of the heap pointers it holds.
static void dump_deep(const char *label, const void *p, size_t n)
{
	dump(label, p, n);
	if (!readable(p, n))
		return;
	for (size_t i = 0; i + 8 <= n; i += 8) {
		const void *q = *(const void *const *)((const uint8_t *)p + i);
		char w[MAX_PATH + 32];
		where(q, w, sizeof w);
		if (!w[0] && readable(q, 0x80)) {
			char l[64];
			sprintf_s(l, sizeof l, "%s+0x%zx*", label, i);
			dump(l, q, 0x80);
		}
	}
}

EXPORT intptr_t WMSD_MixerParamWasChanged(uintptr_t ctl, uintptr_t b, uintptr_t c, uintptr_t d)
{
	(void)ctl;
	(void)c;
	(void)d;
	// eMotion also calls this from inside host calls the queued commands make. Running the queue
	// again there let the next command overwrite the one still running (its line and its static
	// control buffer): wrong values in replies, names read as missing, flips to the wrong aux.
	// The nested call only forwards its notification; the next heartbeat goes on with the queue.
	static volatile LONG busy;
	static int nested;
	if (!InterlockedExchange(&busy, 1)) {
		run_commands();
		net_drain();
		aux_probe_tick();
		assign_tick();
		rot_tick();
		pan_tick();
		InterlockedExchange(&busy, 0);
	} else if (nested < 5) {
		nested++;
		probe_log("heartbeat called from inside a command: queue left for the next one");
	}
	log_flush(0);
	if (readable((void *)b, 0x40)) {
		const uint8_t *pm = (const uint8_t *)b;
		uint32_t pid = *(const uint32_t *)(pm + 0x28);
		if (pid == 0x1b7a)
			meters_on_batch(pm);
		if (pid != 0x1b93 && pid != 0x1b7a) {
			char line[256];
			int n = snprintf(line, sizeof line, "par %u %d %.9g ", pid, *(const int32_t *)(pm + 0x2c), *(const double *)(pm + 0x35));
			for (int i = 0; i < 0x40 && n > 0 && n + 3 < (int)sizeof line; i++)
				n += snprintf(line + n, sizeof line - (size_t)n, "%02x", pm[i]);
			if (n > 0 && n + 1 < (int)sizeof line) {
				line[n++] = '\n';
				net_broadcast_level(1, 1, line, (size_t)n);
			}
		}
	}
	if (!g_debug || !readable((void *)b, 0x40))
		return 0;
	uint32_t id = *(const uint32_t *)((const uint8_t *)b + 0x28);
	EnterCriticalSection(&g_lock);
	int k = 0;
	while (k < g_nIds && g_ids[k] != id)
		k++;
	if (k == g_nIds && g_nIds < MAX_IDS)
		g_ids[g_nIds++] = id;
	LONG seen = k < MAX_IDS ? ++g_idCount[k] : 0;
	LeaveCriticalSection(&g_lock);
	if (seen <= 3) {
		probe_log("WMSD_MixerParamWasChanged id=0x%x (#%ld of this id)", id, seen);
		dump_deep("param", (void *)b, 0x100);
	} else if (seen % 1000 == 0) {
		probe_log("WMSD_MixerParamWasChanged id=0x%x count=%ld", id, seen);
	}
	return 0;
}

// ── Templates: the exact WSMixerControl eMotion used for each (group, cid). ─────────
#define CTL_SIZE 0x1d8
#define MAX_TPL 128
static uint8_t g_tpl[MAX_TPL][CTL_SIZE];
static uint32_t g_tplKey[MAX_TPL];
static int g_nTpl;

static void remember_template(const uint8_t *m)
{
	if (*(const uint32_t *)m != CTL_SIZE || !readable(m, CTL_SIZE))
		return;
	uint32_t key = (*(const uint32_t *)(m + 0x34) << 16) ^ (*(const uint32_t *)(m + 0x40) & 0xffff);
	EnterCriticalSection(&g_lock);
	int k = 0;
	while (k < g_nTpl && g_tplKey[k] != key)
		k++;
	if (k == g_nTpl && g_nTpl < MAX_TPL) {
		g_tplKey[k] = key;
		memcpy(g_tpl[k], m, CTL_SIZE);
		g_nTpl++;
	}
	LeaveCriticalSection(&g_lock);
}

static int find_template(int group, int cid, uint8_t *out)
{
	uint32_t key = ((uint32_t)group << 16) ^ ((uint32_t)cid & 0xffff);
	int found = 0;
	EnterCriticalSection(&g_lock);
	for (int k = 0; k < g_nTpl; k++)
		if (g_tplKey[k] == key) {
			memcpy(out, g_tpl[k], CTL_SIZE);
			found = 1;
			break;
		}
	LeaveCriticalSection(&g_lock);
	return found;
}

// ── Command file, polled on eMotion's driver thread (MixerParamWasChanged). ─────
//   set <trackType> <track> <group> <cid> <value>   -> host SetMixerControl (api[0])
//   get <trackType> <track> <group> <cid>           -> host GetMixerControl (api[1])
typedef intptr_t (*host_fn)(void *core, void *ctl);

// Modifier keys the `key` command can hold (left-hand keys, as the keyboard sends them).
#ifndef _WIN32
#define VK_LCONTROL 0xA2
#define VK_LMENU 0xA4
#define VK_LSHIFT 0xA0
#endif
#define KEY_COUNT 3
static const struct {
	const char *name;
	WORD vk;
} g_keys[KEY_COUNT] = {{"ctrl", VK_LCONTROL}, {"alt", VK_LMENU}, {"shift", VK_LSHIFT}};
static int keys_set(int k, int down, unsigned client);
static void keys_release_owner_locked(unsigned client);

static int key_index(const char *name)
{
	for (int k = 0; k < KEY_COUNT; k++)
		if (strcmp(name, g_keys[k].name) == 0)
			return k;
	return -1;
}

// ── "Run function" (what an LV1 Control / MiDiPLUS shortcut sends) ──────────────
// WSSurfaceUserKeyCommand wrapped in a struct-type-3 envelope (id 0xfbf) and sent via
// host api[6]; the core re-broadcasts it to the surfaces (the GUI executes it).
// The envelope holds a WavesLib WCStMemObj, built with the exports of a loaded
// Waves driver so allocation/free use the same allocator.
typedef void *(*mo_ctor_t)(void *self);
typedef int (*mo_assign_t)(void *self, const char *p, size_t n);
typedef void (*mo_dtor_t)(void *self);
static mo_ctor_t g_moCtor;
static mo_assign_t g_moAssign;
static mo_dtor_t g_moDtor;
static char g_wavesVer[64]; // WavesLib version in the decorated names ("17_3_135", "17_10_50"...)

#ifdef _WIN32
/** An export of a loaded module whose name starts and ends as given: the WavesLib version is part
 *  of the decorated names (wvWavesV17_3_108, wvWavesV17_3_135...), so it is matched, not fixed. */
static void *find_export(HMODULE h, const char *prefix, const char *suffix, char *versionOut, size_t versionCap)
{
	const uint8_t *base = (const uint8_t *)h;
	const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)base;
	if (dos->e_magic != IMAGE_DOS_SIGNATURE)
		return NULL;
	const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
	const IMAGE_DATA_DIRECTORY *dir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
	if (!dir->VirtualAddress || !dir->Size)
		return NULL;
	const IMAGE_EXPORT_DIRECTORY *ex = (const IMAGE_EXPORT_DIRECTORY *)(base + dir->VirtualAddress);
	const DWORD *names = (const DWORD *)(base + ex->AddressOfNames);
	const WORD *ordinals = (const WORD *)(base + ex->AddressOfNameOrdinals);
	const DWORD *funcs = (const DWORD *)(base + ex->AddressOfFunctions);
	const size_t pl = strlen(prefix), sl = strlen(suffix);
	for (DWORD i = 0; i < ex->NumberOfNames; i++) {
		const char *name = (const char *)(base + names[i]);
		const size_t nl = strlen(name);
		if (nl < pl + sl || strncmp(name, prefix, pl) != 0 || strcmp(name + nl - sl, suffix) != 0)
			continue;
		if (versionOut && versionCap) {
			const size_t vl = nl - pl - sl < versionCap - 1 ? nl - pl - sl : versionCap - 1;
			memcpy(versionOut, name + pl, vl);
			versionOut[vl] = 0;
		}
		return (void *)(base + funcs[ordinals[i]]);
	}
	return NULL;
}
#endif

#ifndef _WIN32
/** A global function of a loaded image (name containing imageSub) whose symbol is "__ZN<n>wvWavesV"
 *  + version + suffix, from the image's symbol table: the WavesLib version is part of the name. */
static void *find_waves_symbol(const char *imageSub, const char *suffix, char *versionOut, size_t versionCap)
{
	const size_t sl = strlen(suffix);
	for (uint32_t i = 0; i < _dyld_image_count(); i++) {
		const char *image = _dyld_get_image_name(i);
		if (!image || !strstr(image, imageSub))
			continue;
		const struct mach_header_64 *mh = (const struct mach_header_64 *)_dyld_get_image_header(i);
		if (!mh || mh->magic != MH_MAGIC_64)
			continue;
		const intptr_t slide = _dyld_get_image_vmaddr_slide(i);
		const struct symtab_command *st = NULL;
		const struct segment_command_64 *linkedit = NULL;
		const struct load_command *lc = (const struct load_command *)(mh + 1);
		for (uint32_t k = 0; k < mh->ncmds; k++) {
			if (lc->cmd == LC_SYMTAB)
				st = (const struct symtab_command *)lc;
			else if (lc->cmd == LC_SEGMENT_64 && strcmp(((const struct segment_command_64 *)lc)->segname, "__LINKEDIT") == 0)
				linkedit = (const struct segment_command_64 *)lc;
			lc = (const struct load_command *)((const uint8_t *)lc + lc->cmdsize);
		}
		if (!st || !linkedit)
			continue;
		const uint8_t *base = (const uint8_t *)(uintptr_t)(linkedit->vmaddr + (uint64_t)slide - linkedit->fileoff);
		const struct nlist_64 *syms = (const struct nlist_64 *)(base + st->symoff);
		const char *strs = (const char *)(base + st->stroff);
		for (uint32_t k = 0; k < st->nsyms; k++) {
			if ((syms[k].n_type & N_TYPE) != N_SECT || !(syms[k].n_type & N_EXT))
				continue;
			const char *name = strs + syms[k].n_un.n_strx;
			if (strncmp(name, "__ZN", 4) != 0)
				continue;
			const char *v = name + 4;
			while (*v >= '0' && *v <= '9')
				v++;
			if (strncmp(v, "wvWavesV", 8) != 0)
				continue;
			v += 8;
			const size_t nl = strlen(v);
			if (nl <= sl || strcmp(v + nl - sl, suffix) != 0)
				continue;
			if (versionOut && versionCap) {
				const size_t vl = nl - sl < versionCap - 1 ? nl - sl : versionCap - 1;
				memcpy(versionOut, v, vl);
				versionOut[vl] = 0;
			}
			return (void *)(uintptr_t)(syms[k].n_value + (uint64_t)slide);
		}
	}
	return NULL;
}

static int resolve_memobj(void)
{
	if (g_moCtor && g_moAssign && g_moDtor)
		return 1;
	// eMotion's MatrixControlApp framework exports WavesLib's WCStMemObj (the drivers link it
	// statically); the WavesLib frameworks in Modules, then any image, as fallbacks.
	static const char *images[] = {"MatrixControlApp", "WavesLib1_", ""};
	for (int i = 0; i < 3; i++) {
		char version[64] = "";
		mo_ctor_t c = (mo_ctor_t)find_waves_symbol(images[i], "5Utils10WCStMemObjC1Ev", version, sizeof version);
		mo_assign_t a = (mo_assign_t)find_waves_symbol(images[i], "5Utils10WCStMemObj6AssignEPKcm", NULL, 0);
		mo_dtor_t d = (mo_dtor_t)find_waves_symbol(images[i], "5Utils10WCStMemObjD1Ev", NULL, 0);
		if (c && a && d) {
			g_moCtor = c;
			g_moAssign = a;
			g_moDtor = d;
			strcpy_s(g_wavesVer, sizeof g_wavesVer, version);
			char w[MAX_PATH + 32];
			where((const void *)c, w, sizeof w);
			probe_log("WCStMemObj functions (WavesLib %s) from %s", version, w);
			return 1;
		}
	}
	probe_log("WCStMemObj functions not found in any loaded image");
	return 0;
}
#else
static int resolve_memobj(void)
{
	if (g_moCtor && g_moAssign && g_moDtor)
		return 1;
	static const char *mods[] = {"MixerController_MyMon_Control.dll", "MiDiPLUS_Control.dll", "FaderBank_Control.dll",
				     "Mackie_Control.dll", "MIDI_Control.dll"};
	for (int i = 0; i < 5; i++) {
		HMODULE h = GetModuleHandleA(mods[i]);
		if (!h)
			continue;
		char version[64] = "";
		mo_ctor_t c = (mo_ctor_t)find_export(h, "??0WCStMemObj@Utils@wvWavesV", "@@QEAA@XZ", version, sizeof version);
		mo_assign_t a = (mo_assign_t)find_export(h, "?Assign@WCStMemObj@Utils@wvWavesV", "@@QEAAHPEBD_K@Z", NULL, 0);
		mo_dtor_t d = (mo_dtor_t)find_export(h, "??1WCStMemObj@Utils@wvWavesV", "@@QEAA@XZ", NULL, 0);
		if (c && a && d) {
			g_moCtor = c;
			g_moAssign = a;
			g_moDtor = d;
			strcpy_s(g_wavesVer, sizeof g_wavesVer, version);
			probe_log("WCStMemObj functions (WavesLib %s) from %s", version, mods[i]);
			return 1;
		}
	}
	probe_log("WCStMemObj functions not found in any loaded Waves driver");
	return 0;
}
#endif

// ── Meters ─────────────────────────────────────────────────────────────────────────────
// eMotion's meter engine (MixerCoreSG WCVUMetersImplementer) is fed by registrations: a
// WSMixerControl with +0x20 = 0xe, the track, +0x44 = 1 and a 42-bit meter mask at +0x48,
// keyed by +0xc (only compared as a number, never dereferenced). Values then come with the
// MetersBatch mixer param (0x1b7a, WSMixerParamMeterInfoBatch; 0x1b93 is MetersHeartbeat and
// 0xbbe PresetsDirty): +0x35 points to eMotion's meter table, valid during the call only, then
// the track types it updated (vector at +0x60): entries of 0x4f68 bytes (+0x2c track type, +0x30 track) indexed from
// table+0x9ed000[tt]; meter k = entry + k * 0x1e4, linear peak (1.0 = 0 dBFS) at +0x48, clip
// flag at +0x1d8. Clients get dB.
#define METER_KEY 0x43535246ULL // "CSRF": our registration key
#define METER_MAX_STRIPS 256
#define METER_COUNT 42
static struct {
	int tt, track;
	unsigned long long mask;
	double last[METER_COUNT];
} g_meters[METER_MAX_STRIPS];
static int g_meterCount;
static ULONGLONG g_meterLastSend;
static int g_meterLogged;
static const uint8_t *g_meterTable; // eMotion's meter table, from the last MetersBatch
static void meters_scan(const uint8_t *tbl, int force);

static intptr_t meters_register(int tt, int track, unsigned long long mask)
{
	static uint8_t mc[CTL_SIZE + 64];
	memset(mc, 0, sizeof mc);
	*(uint32_t *)(mc + 0x00) = CTL_SIZE;
	*(uint64_t *)(mc + 0x0c) = METER_KEY;
	*(uint32_t *)(mc + 0x20) = 0xe;
	*(uint32_t *)(mc + 0x24) = 0x20;
	*(int32_t *)(mc + 0x2c) = tt;
	*(int32_t *)(mc + 0x30) = track;
	*(int32_t *)(mc + 0x34) = -1;
	*(int32_t *)(mc + 0x38) = -1;
	*(int32_t *)(mc + 0x3c) = -1;
	*(int32_t *)(mc + 0x40) = -1;
	*(int32_t *)(mc + 0x44) = 1;
	*(uint64_t *)(mc + 0x48) = mask;
	// The local list first: eMotion sends a first batch from inside the registration call.
	int i = 0;
	while (i < g_meterCount && !(g_meters[i].tt == tt && g_meters[i].track == track))
		i++;
	if (mask) {
		if (i == g_meterCount && g_meterCount < METER_MAX_STRIPS)
			g_meterCount++;
		if (i < METER_MAX_STRIPS) {
			g_meters[i].tt = tt;
			g_meters[i].track = track;
			g_meters[i].mask = mask;
			for (int k = 0; k < METER_COUNT; k++)
				g_meters[i].last[k] = 1e9;
		}
	} else if (i < g_meterCount) {
		g_meters[i] = g_meters[--g_meterCount];
	}
	intptr_t rc = ((host_fn)g_api[0])(g_core, mc);
	probe_log("METERS register tt=%d track=%d mask=%llx -> rc=%lld (%d strips)", tt, track, mask, (long long)rc, g_meterCount);
	// Current values at once (with no signal no new batch would come).
	if (mask && g_meterTable)
		meters_scan(g_meterTable, 1);
	return rc;
}

/** A strip's entry in eMotion's meter table (the table was checked readable by the caller). */
static const uint8_t *meter_entry(const uint8_t *tbl, uint32_t tt, uint32_t track)
{
	if (tt > 64)
		return NULL;
	uint32_t first = *(const uint32_t *)(tbl + 0x9ed000 + (size_t)tt * 4);
	if (first > 0x1ff)
		return NULL;
	uint32_t guess = first + track;
	if (guess <= 0x1ff) {
		const uint8_t *e = tbl + (size_t)guess * 0x4f68;
		if (*(const uint32_t *)(e + 0x2c) == tt && *(const uint32_t *)(e + 0x30) == track)
			return e;
	}
	for (uint32_t i = first; i <= 0x1ff; i++) {
		const uint8_t *e = tbl + (size_t)i * 0x4f68;
		if (*(const uint32_t *)(e + 0x2c) == tt && *(const uint32_t *)(e + 0x30) == track)
			return e;
	}
	return NULL;
}

/** Forward the registered meters from eMotion's table (changed ones, or all with force). */
static void meters_scan(const uint8_t *tbl, int force)
{
	if (!tbl || !readable(tbl, 0x9ed000 + 0x100))
		return;
	int found = 0;
	for (int i = 0; i < g_meterCount; i++) {
		const uint8_t *e = meter_entry(tbl, (uint32_t)g_meters[i].tt, (uint32_t)g_meters[i].track);
		if (!e)
			continue;
		found++;
		for (int k = 0; k < METER_COUNT; k++) {
			if (!(g_meters[i].mask & (1ULL << k)))
				continue;
			const uint8_t *m = e + (size_t)k * 0x1e4;
			const double lin = *(const double *)(m + 0x48); // linear peak, 1.0 = 0 dBFS
			int clip = m[0x1d8];
			if (lin != lin)
				continue;
			const double v = lin > 1e-7 ? 20.0 * log10(lin) : -144.0; // sent in dB
			if (g_debug && g_meterLogged < 12 && v != g_meters[i].last[k]) {
				g_meterLogged++;
				probe_log("METERS tt=%d track=%d meter=%d linear=%.4f = %.1f dB clip=%d", g_meters[i].tt, g_meters[i].track, k, lin, v, clip);
			}
			if (!force && !clip && v - g_meters[i].last[k] < 0.25 && g_meters[i].last[k] - v < 0.25)
				continue;
			g_meters[i].last[k] = v;
			char line[96];
			int n = snprintf(line, sizeof line, "mtr %d %d %d %.1f %d\n", g_meters[i].tt, g_meters[i].track, k, v, clip);
			if (n > 0)
				net_broadcast_level(2, 1, line, (size_t)n);
		}
	}
	static int reported = -1;
	if (g_debug && found != reported) {
		reported = found;
		probe_log("METERS table %p: %d of %d strips found", (const void *)tbl, found, g_meterCount);
	}
}

static void meters_on_batch(const uint8_t *param)
{
	const uint8_t *tbl = NULL;
	memcpy(&tbl, param + 0x35, sizeof tbl);
	static int told;
	if (g_debug && told < 3) {
		told++;
		probe_log("METERS batch: table %p readable=%d", (const void *)tbl, readable(tbl, 0x9ed000 + 0x100));
	}
	if (!readable(tbl, 0x9ed000 + 0x100))
		return;
	g_meterTable = tbl;
	if (!g_meterCount)
		return;
	ULONGLONG now = GetTickCount64();
	if (now - g_meterLastSend < 66) // at most ~15 updates per second
		return;
	g_meterLastSend = now;
	meters_scan(tbl, 0);
}

// Host callbacks are only ever called when they point into MixerCoreSG and the core
// object is readable (a bad pointer here would take eMotion down).
static int host_ok(int which)
{
	if (!g_core || !g_api)
		return 0;
	char w[MAX_PATH + 32];
	where(g_api[which], w, sizeof w);
	return strstr(w, "MixerCoreSG") && readable(g_core, 0x50);
}

// fn|uk <action> <selectionIndex> <trackType> <trackIndex> [value] [senderId]
// ── Ctrl+Alt + drag on a pan knob = rotate ───────────────────────────────────────────────
// Pressing a knob makes eMotion send that control with its current value and flags 0 (a
// touch). With Ctrl+Alt held it touches the width (g7 cid 5) of the pan knob and does
// nothing else, so that touch names the strip; the drag is then followed from the mouse
// on the heartbeat and written to the strip's rotate (g7 cid 2, degrees -45..45).
#define ROT_DEG_PER_PX 0.36 // full range over 250 px; Shift: a quarter of that
#define ROT_IDLE_MS 10000 // a touch drag (no mouse button to watch) ends after this long without movement
static struct {
	volatile LONG active;
	volatile LONG released; // eMotion released the touched control (flags 0x40)
	int tt, track;
	int group, sec, cid; // what is rotated: g7 cid 2 (output) or g5 secType=aux cid 3 (a send)
	int mouse;           // the left mouse button was down at the touch (else: a touch screen)
	LONG lastY;
	ULONGLONG lastMove;
	double value; // NAN until read
	// The control eMotion touched (the width or the pan / balance) and its raw value then: eMotion on
	// the Mac also drags it with Control+Option held, so it is put back while we rotate (rot_guard).
	int touchCid;
	double touchRaw;
	volatile LONG restore;
	ULONGLONG guardUntil;
} g_rot;
#define ROT_GUARD_MS 500 // the touched control is still put back this long after the drag

#ifndef _WIN32
static volatile LONG g_macKeys; // GUI thread's reading (AppKit + CoreGraphics, every 40 ms): 1 Control, 2 Option, 4 Shift, 8 button

void cs_set_keys(unsigned keys)
{
	InterlockedExchange(&g_macKeys, (LONG)keys);
}
#endif

static int key_down(int vk)
{
#ifndef _WIN32
	const LONG bit = vk == VK_CONTROL ? 1 : vk == VK_MENU ? 2 : vk == VK_SHIFT ? 4 : 8;
	if (g_macKeys & bit)
		return 1;
#endif
	return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

static void rot_touch(const uint8_t *m)
{
	const int32_t *i = (const int32_t *)m;
	const int cid = i[0x40 / 4], group = i[0x34 / 4], sec = i[0x38 / 4];
	const int output = group == 7 && sec == -1 && (cid == 5 || cid == 6);
	const int send = group == 5 && sec >= 0 && sec < 64 && (cid == 6 || cid == 7);
	if ((!output && !send) || i[0x3c / 4] != -1 || i[0x08 / 4] != 0)
		return;
	if (g_debug)
		probe_log("ROT touch? tt=%d track=%d group=%d sec=%d cid=%d ctrl=%d alt=%d button=%d active=%d", i[0x2c / 4], i[0x30 / 4], group, sec, cid,
			  key_down(VK_CONTROL), key_down(VK_MENU), key_down(VK_LBUTTON), (int)g_rot.active);
	if (g_rot.active || !key_down(VK_CONTROL) || !key_down(VK_MENU))
		return;
	if (!GetPrivateProfileIntA("shortcuts", "rotateDrag", 1, cs_ini_path())) // off in the settings window
		return;
	POINT pt;
	if (!GetCursorPos(&pt))
		return;
	g_rot.tt = i[0x2c / 4];
	g_rot.track = i[0x30 / 4];
	g_rot.group = group;
	g_rot.sec = output ? -1 : sec;
	g_rot.cid = output ? 2 : 3;
	g_rot.lastY = pt.y;
	g_rot.lastMove = GetTickCount64();
	g_rot.mouse = key_down(VK_LBUTTON);
	g_rot.value = NAN;
	g_rot.touchCid = cid;
	g_rot.touchRaw = *(const double *)(m + 0x48);
	InterlockedExchange(&g_rot.restore, 0);
	InterlockedExchange(&g_rot.released, 0);
	InterlockedExchange(&g_rot.active, 1);
	probe_log("ROT start tt=%d track=%d %s (touch on cid %d)", g_rot.tt, g_rot.track, output ? "output" : "send", cid);
}

/** eMotion released a control of the strip being rotated (flags 0x40): the drag is over. */
static void rot_release(const uint8_t *m)
{
	const int32_t *i = (const int32_t *)m;
	if (g_rot.active && (i[0x08 / 4] & 0x40) && i[0x2c / 4] == g_rot.tt && i[0x30 / 4] == g_rot.track && i[0x34 / 4] == g_rot.group)
		InterlockedExchange(&g_rot.released, 1);
}

/** eMotion moved the control it touched while we rotate (on the Mac, Control+Option + drag also
 *  moves the width, slowly: noticed once the rotate stops at its end): put it back on the heartbeat,
 *  during the drag and shortly after it. Our own write comes back with the same value. */
static void rot_guard(const uint8_t *m)
{
	const int32_t *i = (const int32_t *)m;
	if (!g_rot.active && GetTickCount64() > g_rot.guardUntil)
		return;
	if (i[0x2c / 4] != g_rot.tt || i[0x30 / 4] != g_rot.track || i[0x34 / 4] != g_rot.group || i[0x38 / 4] != g_rot.sec ||
	    i[0x40 / 4] != g_rot.touchCid || i[0x44 / 4] != 0)
		return;
	if (fabs(*(const double *)(m + 0x48) - g_rot.touchRaw) > 0.5)
		InterlockedExchange(&g_rot.restore, 1);
}

static void rot_restore(void)
{
	static uint8_t c[CTL_SIZE + 64];
	memset(c, 0, sizeof c);
	*(uint32_t *)(c + 0x00) = CTL_SIZE;
	*(uint32_t *)(c + 0x24) = 0x20;
	*(int32_t *)(c + 0x2c) = g_rot.tt;
	*(int32_t *)(c + 0x30) = g_rot.track;
	*(int32_t *)(c + 0x34) = g_rot.group;
	*(int32_t *)(c + 0x38) = g_rot.sec;
	*(int32_t *)(c + 0x3c) = -1;
	*(int32_t *)(c + 0x40) = g_rot.touchCid;
	*(int32_t *)(c + 0x44) = 0; // raw, as eMotion reported it at the touch
	*(double *)(c + 0x48) = g_rot.touchRaw;
	const intptr_t rc = ((host_fn)g_api[0])(g_core, c);
	if (g_debug)
		probe_log("ROT put cid %d of tt=%d track=%d back to raw %.1f -> rc=%lld", g_rot.touchCid, g_rot.tt, g_rot.track, g_rot.touchRaw,
			  (long long)rc);
}

/** Read (set = 0) or write (set = 1) the rotate of the dragged strip, in degrees. */
static intptr_t rot_ctl(int set, double *deg)
{
	static uint8_t c[CTL_SIZE + 64];
	memset(c, 0, sizeof c);
	*(uint32_t *)(c + 0x00) = CTL_SIZE;
	*(uint32_t *)(c + 0x24) = 0x20;
	*(int32_t *)(c + 0x2c) = g_rot.tt;
	*(int32_t *)(c + 0x30) = g_rot.track;
	*(int32_t *)(c + 0x34) = g_rot.group;
	*(int32_t *)(c + 0x38) = g_rot.sec;
	*(int32_t *)(c + 0x3c) = -1;
	*(int32_t *)(c + 0x40) = g_rot.cid;
	*(int32_t *)(c + 0x44) = 3; // real-world units
	*(double *)(c + 0x48) = set ? *deg : -12345;
	intptr_t rc = ((host_fn)g_api[set ? 0 : 1])(g_core, c);
	if (!set)
		*deg = *(double *)(c + 0x48);
	return rc;
}

static void rot_tick(void)
{
	if (g_rot.restore && host_ok(0)) {
		InterlockedExchange(&g_rot.restore, 0);
		rot_restore();
	}
	if (!g_rot.active)
		return;
	// The drag ends when the mouse button goes up, when eMotion releases the knob (touch screens
	// may not report a mouse button) or after a while without movement.
	if ((g_rot.mouse && !key_down(VK_LBUTTON)) || g_rot.released || GetTickCount64() - g_rot.lastMove > ROT_IDLE_MS) {
		g_rot.guardUntil = GetTickCount64() + ROT_GUARD_MS;
		InterlockedExchange(&g_rot.active, 0);
		probe_log("ROT end tt=%d track=%d rotate=%.1f", g_rot.tt, g_rot.track, g_rot.value);
		return;
	}
	if (!host_ok(0) || !host_ok(1))
		return;
	if (isnan(g_rot.value)) {
		double v = 0;
		intptr_t rc = rot_ctl(0, &v);
		if (rc != 0 || !(v >= -45.0 && v <= 45.0)) {
			InterlockedExchange(&g_rot.active, 0);
			probe_log("ROT tt=%d track=%d: no rotate here (rc=%lld value=%g)", g_rot.tt, g_rot.track, (long long)rc, v);
			return;
		}
		g_rot.value = v;
	}
	POINT pt;
	if (!GetCursorPos(&pt) || pt.y == g_rot.lastY)
		return;
	const double step = key_down(VK_SHIFT) ? ROT_DEG_PER_PX / 4 : ROT_DEG_PER_PX;
	double v = g_rot.value + (double)(g_rot.lastY - pt.y) * step;
	g_rot.lastY = pt.y;
	g_rot.lastMove = GetTickCount64();
	if (v < -45.0)
		v = -45.0;
	if (v > 45.0)
		v = 45.0;
	v = floor(v * 10.0 + 0.5) / 10.0;
	if (v == g_rot.value)
		return;
	if (rot_ctl(1, &v) == 0) {
		g_rot.value = v;
		cs_pan_set_rot(g_rot.tt, g_rot.track, g_rot.sec, v);
	}
}

// ── Combined aux index (sends on fader / flips) ──
// Mixer views number their auxes in one index: FX buses first, then the Monitor buses. Up to eMotion
// 17.3 the Monitors start after the session's FX buses (the topology's FX count: Mon 1 = 8 with 8 FX);
// from 17.10 at a fixed 16 (a member of the topology copy that every 17.10 driver sets to 16 in its
// constructor and reads where {track type, index} becomes the combined index). Sends (group 5) take the
// same index as section type (verified on 17.10: Ch 1 -> Mon 1 = secType 16). The module speaks the
// 17.3 numbering (FX count + Monitor): "flip" and the group 5 controls are renumbered both ways.
static struct {
	int tt, track, aux;
	ULONGLONG trackAt, auxAt;
} g_flipSeen[2];

#ifdef _WIN32
/** The code of SurfaceDriver_App.dll (eMotion's mixer views), 0 when it is not loaded. */
static int sda_text(const uint8_t **t, size_t *n)
{
	HMODULE m = GetModuleHandleA("SurfaceDriver_App.dll");
	if (!m)
		return 0;
	const uint8_t *b = (const uint8_t *)m;
	const IMAGE_NT_HEADERS64 *nt = (const IMAGE_NT_HEADERS64 *)(b + ((const IMAGE_DOS_HEADER *)b)->e_lfanew);
	const IMAGE_SECTION_HEADER *s = IMAGE_FIRST_SECTION(nt);
	for (int i = 0; i < nt->FileHeader.NumberOfSections; i++)
		if (memcmp(s[i].Name, ".text", 6) == 0) {
			*t = b + s[i].VirtualAddress;
			*n = s[i].Misc.VirtualSize;
			return 1;
		}
	return 0;
}

/** Where Monitors start according to SurfaceDriver_App's own conversion, -1 when it is not the 17.10
 *  kind: cmp eax, 2 / jne / mov eax, [rcx+4] / cmp eax, [rdx+D] (the FX slots member at D), then D's
 *  only initialisation, mov dword [reg+D], imm32. */
static int aux_scan_mapper(void)
{
	const uint8_t *t = NULL;
	size_t n = 0;
	if (!sda_text(&t, &n))
		return -1;
	uint32_t disp = 0;
	int found = 0;
	for (size_t i = 0; i + 14 <= n; i++)
		if (t[i] == 0x83 && t[i + 1] == 0xf8 && t[i + 2] == 0x02 && t[i + 3] == 0x75 && t[i + 5] == 0x8b &&
		    t[i + 6] == 0x41 && t[i + 7] == 0x04 && t[i + 8] == 0x3b && t[i + 9] == 0x82) {
			const uint32_t d = *(const uint32_t *)(t + i + 10);
			if (found && d != disp)
				return -1;
			disp = d;
			found = 1;
		}
	if (!found || disp < 0x100)
		return -1;
	int imm = -1;
	for (size_t i = 0; i + 10 <= n; i++)
		if (t[i] == 0xc7 && (t[i + 1] & 0xf8) == 0x80 && (t[i + 1] & 7) != 4 && *(const uint32_t *)(t + i + 2) == disp) {
			const uint32_t v = *(const uint32_t *)(t + i + 6);
			if (v == 0 || v > 64 || (imm >= 0 && (uint32_t)imm != v))
				return -1;
			imm = (int)v;
		}
	return imm;
}
#endif

/** Where Monitors start in the running eMotion's combined aux index, -1 = not known. */
#ifdef _WIN32
// SurfaceDriver_App's conversion is read once on a background thread (never on eMotion's threads).
static volatile LONG g_auxCode = -2; // -2 not read yet, -1 not the 17.10 kind, else where Monitors start

static DWORD WINAPI aux_code_thread(LPVOID unused)
{
	(void)unused;
	cs_thread_low(1);
	const ULONGLONG t0 = GetTickCount64();
	const int v = aux_scan_mapper();
	InterlockedExchange(&g_auxCode, v);
	probe_log("combined aux index: SurfaceDriver_App's code says %d (%llu ms, background)", v, (unsigned long long)(GetTickCount64() - t0));
	return 0;
}

static void aux_code_start(void)
{
	static volatile LONG started;
	if (InterlockedExchange(&started, 1))
		return;
	HANDLE h = CreateThread(NULL, 0, aux_code_thread, NULL, 0, NULL);
	if (h)
		CloseHandle(h);
	else
		InterlockedExchange(&g_auxCode, -1);
}
#endif

static int aux_mon_base(void)
{
	static ULONGLONG lastTry;
	if (g_monFixed < 0 && GetTickCount64() - lastTry >= 5000) {
		lastTry = GetTickCount64();
		int fixed = -1;
		const char *how = "";
#ifdef _WIN32
		const LONG code = g_auxCode;
		if (code > 0) {
			fixed = code;
			how = "SurfaceDriver_App";
		}
#endif
		if (fixed < 0) {
			int major = 0, minor = 0;
			if (!g_wavesVer[0])
				resolve_memobj();
			if (sscanf_s(g_wavesVer, "%d_%d", &major, &minor) != 2)
				return g_topoFx; // eMotion's version unknown: try again in a while
			fixed = major > 17 || (major == 17 && minor >= 10) ? 16 : 0;
			how = fixed ? "assumed for eMotion 17.10+" : "after the FX buses (eMotion 17.3)";
#ifdef _WIN32
			if (code == -2) // the code is still being read: use the version meanwhile, decide later
				return fixed ? fixed : g_topoFx;
#endif
		}
		g_monFixed = fixed;
		snprintf(g_monHow, sizeof g_monHow, "%s", how);
		probe_log("combined aux index: Monitors start at %s%d (%s; WavesLib %s, %d FX)", fixed ? "" : "FX count = ",
			  fixed ? fixed : g_topoFx, how, g_wavesVer[0] ? g_wavesVer : "?", g_topoFx);
	}
	return g_monFixed > 0 ? g_monFixed : g_topoFx;
}

/** The module's aux index (17.3 numbering: FX count + Monitor) in the running eMotion's numbering. */
static int aux_from_module(int aux)
{
	const int base = aux_mon_base();
	if (base < 0 || g_topoFx < 0 || aux < g_topoFx)
		return aux;
	return base + (aux - g_topoFx);
}

/** eMotion's combined aux index in the module's numbering (FX count + Monitor). */
static int aux_to_module(int aux)
{
	const int base = aux_mon_base();
	if (base < 0 || g_topoFx < 0 || aux < base)
		return aux;
	return g_topoFx + (aux - base);
}

/** Sends (group 5) take the aux as section type: renumbered between the module and eMotion. */
static int send_sec_in(int group, int secType)
{
	return group == 5 && secType >= 0 ? aux_from_module(secType) : secType;
}

static int send_sec_out(int group, int secType)
{
	return group == 5 && secType >= 0 ? aux_to_module(secType) : secType;
}

/** A view announced the track its master fader shows (msg 3) and the combined index it flipped to
 *  (msg 4): with a Monitor that tells where Monitors start, whatever the eMotion version. */
static void aux_learn(int view)
{
	const ULONGLONG now = GetTickCount64();
	if (g_flipSeen[view].tt != 25 || g_flipSeen[view].aux < 0 || now - g_flipSeen[view].trackAt > 1000 ||
	    now - g_flipSeen[view].auxAt > 1000)
		return;
	const int base = g_flipSeen[view].aux - g_flipSeen[view].track;
	if (base <= 0 || base > 64 || base == aux_mon_base())
		return;
	probe_log("combined aux index: Mixer %d flipped to Mon %d = aux %d, so Monitors start at %d (was %d)", view + 1,
		  g_flipSeen[view].track + 1, g_flipSeen[view].aux, base, aux_mon_base());
	g_monFixed = base == g_topoFx ? 0 : base;
	snprintf(g_monHow, sizeof g_monHow, "learnt from Mixer %d", view + 1);
}

/** A control's text read straight from eMotion (heartbeat thread), "" when it has none. */
static void probe_text(int tt, int track, int group, int secType, int cid, char *out, size_t cap)
{
	static uint8_t c[CTL_SIZE + 64];
	memset(c, 0, sizeof c);
	*(uint32_t *)(c + 0x00) = CTL_SIZE;
	*(uint32_t *)(c + 0x24) = 0x20;
	*(int32_t *)(c + 0x2c) = tt;
	*(int32_t *)(c + 0x30) = track;
	*(int32_t *)(c + 0x34) = group;
	*(int32_t *)(c + 0x38) = secType;
	*(int32_t *)(c + 0x3c) = -1;
	*(int32_t *)(c + 0x40) = cid;
	*(double *)(c + 0x48) = -12345;
	out[0] = 0;
	if (((host_fn)g_api[1])(g_core, c) == 0)
		ctl_text(c, out, cap);
}

// Ask eMotion itself where Monitors start: the sends of input 1 name their destination (group 5,
// secType = combined aux, cid 0 text: "Fx 1"... "Mon 1"... as the session names them), so the index
// where the first Monitors' names appear in order is the answer, whatever the build. Heartbeat thread,
// every 10 s until the session's names are there (12 tries); overrides the other ways.
static ULONGLONG g_auxProbeAt;

static void aux_probe_tick(void)
{
	if (g_auxProbed > 0 || g_auxProbed <= -12 || g_topoMon == 0 || !host_ok(1))
		return;
	const ULONGLONG now = GetTickCount64();
	if (now - g_auxProbeAt < 10000)
		return;
	g_auxProbeAt = now;
	g_auxProbed--;
	char mon[3][0x81], t[0x81];
	const int n = g_topoMon > 0 && g_topoMon < 3 ? g_topoMon : 3;
	for (int i = 0; i < n; i++) {
		probe_text(25, i, 8, -1, -1, mon[i], sizeof mon[i]);
		if (!mon[i][0])
			return; // the session's names are not there yet
	}
	int start = -1, fx = 0;
	for (int k = 0; k < 64 && start < 0; k++) {
		probe_text(0, 0, 5, k, 0, t, sizeof t);
		if (k == fx && t[0] && strcmp(t, mon[0]) != 0)
			fx++; // the FX block before the Monitors
		if (strcmp(t, mon[0]) != 0 || k + n > 64)
			continue;
		int same = 1;
		for (int i = 1; i < n && same; i++) {
			probe_text(0, 0, 5, k + i, 0, t, sizeof t);
			same = strcmp(t, mon[i]) == 0;
		}
		if (same)
			start = k;
	}
	if (start < 0) {
		probe_log("combined aux index: no send of input 1 is named '%s' (try %d)", mon[0], -g_auxProbed);
		return;
	}
	g_auxProbed = 1;
	g_monFixed = start == g_topoFx ? 0 : start;
	snprintf(g_monHow, sizeof g_monHow, "asked eMotion (send names)");
	probe_log("combined aux index: eMotion's sends name '%s' at %d (%d FX before it, topology %d FX): Monitors start at %d",
		  mon[0], start, fx, g_topoFx, start);
}

// ── Mixer view layout and pan values, for the knob overlay (Ctrl = width, Ctrl+Alt = rotate) ──
// eMotion sends every surface the state of a mixer view (InterMapper msg 0 from src 0 = Mixer 1,
// 1 = Mixer 2) when it is shown or changes bank: +0x14 (double) = its current layer, then from
// +0x9d 32 layer records of 388 bytes: char name[128], 32 x {i32 track type, i32 track}, i32 count.
#define LAYOUT_LAYERS 32
#define LAYOUT_STRIPS 32
#define LAYOUT_REC 388
#define PAN_TT 32
#define PAN_TRACKS 128
static SRWLOCK g_layoutLock = SRWLOCK_INIT;
static struct {
	int known, view;
	int layer[2];
	int flipAux[2];   // sends on fader: the combined aux index the view shows, -1 = none
	int flipKnown[2]; // a flip message came for that view (else: not flipped)
	int count[LAYOUT_LAYERS];
	int tt[LAYOUT_LAYERS][LAYOUT_STRIPS], track[LAYOUT_LAYERS][LAYOUT_STRIPS];
} g_layout;

static void layout_from_message(const uint8_t *m)
{
	if (!readable(m, 0x460) || *(const uint32_t *)(m + 4) != 4 || *(const uint32_t *)(m + 0x24) != 0xfbf)
		return;
	const uint8_t *data = *(const uint8_t *const *)(m + 0x448);
	const size_t size = *(const size_t *)(m + 0x450);
	if (!data || size < 0x1c || size > 0x10000 || !readable(data, size))
		return;
	const uint32_t *u = (const uint32_t *)data;
	const int view = (int)u[2];
	if (view != 0 && view != 1)
		return;
	if (u[1] == 3 && size >= 0x1c) { // the track its master fader shows (2 FX / 25 Mon = flipped, 3 = LR)
		g_flipSeen[view].tt = (int)u[0x14 / 4];
		g_flipSeen[view].track = (int)u[0x18 / 4];
		g_flipSeen[view].trackAt = GetTickCount64();
		aux_learn(view);
		return;
	}
	if (u[1] == 4 && size >= 0x1c) { // flip (sends on fader) on / off
		AcquireSRWLockExclusive(&g_layoutLock);
		g_layout.flipAux[view] = u[0x18 / 4] ? (int)u[0x14 / 4] : -1;
		g_layout.flipKnown[view] = 1;
		ReleaseSRWLockExclusive(&g_layoutLock);
		g_flipSeen[view].aux = u[0x18 / 4] ? (int)u[0x14 / 4] : -1;
		g_flipSeen[view].auxAt = GetTickCount64();
		aux_learn(view);
		if (g_debug)
			probe_log("LAYOUT Mixer %d sends on fader: aux %d", view + 1, u[0x18 / 4] ? (int)u[0x14 / 4] : -1);
		return;
	}
	if (u[1] != 0 || size < 0x9d + LAYOUT_LAYERS * LAYOUT_REC)
		return;
	const double value = *(const double *)(data + 0x14);
	AcquireSRWLockExclusive(&g_layoutLock);
	for (int l = 0; l < LAYOUT_LAYERS; l++) {
		const uint8_t *rec = data + 0x9d + (size_t)l * LAYOUT_REC;
		const int n = *(const int32_t *)(rec + 0x180);
		g_layout.count[l] = n < 0 || n > LAYOUT_STRIPS ? 0 : n;
		for (int i = 0; i < LAYOUT_STRIPS; i++) {
			g_layout.tt[l][i] = *(const int32_t *)(rec + 0x80 + i * 8);
			g_layout.track[l][i] = *(const int32_t *)(rec + 0x84 + i * 8);
		}
	}
	modes_from_state(view, data, size);
	const int layer = value >= 0 && value < LAYOUT_LAYERS ? (int)value : 0;
	g_layout.view = view;
	g_layout.layer[view] = layer;
	g_layout.known = 1;
	const int count = g_layout.count[layer];
	ReleaseSRWLockExclusive(&g_layoutLock);
	if (g_debug)
		probe_log("LAYOUT Mixer %d shows layer %d '%.40s' (%d strips)", view + 1, layer,
			  (const char *)(data + 0x9d + (size_t)layer * LAYOUT_REC), count);
}

// ── Mixer mode presets (the 8 "Modes" presets of each mixer view) ──
// Current preset: the view-state message (InterMapper msg 0, 0x3558 bytes) carries the preset's
// id in the session (1-8) at its end (see modes_from_state); "sig modePreset [view,id]" goes out when it changes.
// Recall: eMotion's GUI hands a click in its Modes panel to the view's mapper (SurfaceDriver_App,
// class WCMapperOverview_App) as a surface event: section 2 (Modes) at +0x20, control 0x1b + preset
// at +0x22, event 5 (press) at +0x2c, value at +0x38. The driver finds the mappers (RTTI vftable,
// then a memory scan), the dispatcher (the function that calls the Modes handler, which logs
// "..._Modes_LoadPreset"), and hands it the same event on the GUI thread. Names: the session's
// ovv_modes_presets records, read through the data layer the mapper uses (mm_layout_t.db).
static int g_modePreset[2] = {-1, -1};
// The view state's current preset member, learnt for builds not seen yet (vs_preset_at).
static struct {
	size_t size, at;
	size_t code;   // the member SurfaceDriver_App's code points at (vs_preset_from_code)
	size_t seen;   // the last view state size received
	uint64_t cand; // bit k: offset size - 4 - k still possible
	unsigned ids;  // the ids seen in recalls (bits)
	int expect, expectView;
	ULONGLONG expectAt;
} g_vs;
static int g_mixLayer[2] = {-1, -1}; // (active << 1) | mix, -1 unknown

/** A recall the driver asked for: the view state that follows tells where it keeps the preset. */
void cs_vs_expect(int view, int preset)
{
	g_vs.expect = preset;
	g_vs.expectView = view;
	g_vs.expectAt = GetTickCount64();
}

#ifndef _WIN32
int cs_modes_mix_layer(int view, int *active, int *mix); // companion_surface_macmodes.cpp
void cs_modes_info(char *out, size_t cap);
#endif


#ifdef _WIN32
#define MODES_MAX_MAPPERS 8
typedef struct {
	uint8_t *p;
	size_t n;
} mm_sec;
static struct {
	int state; // 0 not searched, 1 searching, 2 found, -1 failed
	char why[128];
	uint8_t *base;
	mm_sec text, rdata, data;
	void **vtable;     // WCMapperOverview_App (the dispatcher's slot is found in it)
	void **vtables[4]; // the classes views are made of: _LV (LV1), _MR, _SGStudio, the base
	int nVtables;
	void **recVtable;
	void *modes;
	void *dispatch;
	int slot;
	uint8_t *inst[MODES_MAX_MAPPERS];
	int count;
	int view[MODES_MAX_MAPPERS];
	ULONGLONG scanMs;
	size_t scanned;     // bytes the last search read
	int light;          // the views came from the app object (no heap scan)
	int failed;         // the last search found nothing
	ULONGLONG failAt;
} g_mm;

/* The mapper members the driver reads move between eMotion builds (17.10 put 8 more bytes early in
 * the class, +0xf4 on, and more before the INPUTS / MIX state; the InterMapper surface at +0xf0
 * stays). The scan works them out (mm_derive): the view selection from the live mappers, the data
 * layer, the names call and the INPUTS / MIX state from SurfaceDriver_App's own code. The builds
 * seen so far are kept as a fallback, and a layout is only used once a live mapper agrees with it. */
typedef struct {
	char name[24];
	unsigned db;      // data layer (names), pointer
	unsigned sel;     // view selection (0, 1, 10)
	unsigned vt2;     // a secondary vftable (validation): sel + 0x10
	unsigned inMode;  // INPUT / MIX mode on (byte)
	unsigned inMix;   // 0 INPUTS / 1 MIX shown (byte)
	unsigned span;    // bytes the object reaches at least
	unsigned names;   // the data layer accessor's call that loads a record (vftable byte offset)
} mm_layout_t;
static const mm_layout_t g_mmLayouts[] = {
	{"17.3", 0x7ff8, 0x8058, 0x8068, 0x98b9, 0x98ba, 0x9900, 0xaf8},
	{"17.10", 0x8000, 0x8060, 0x8070, 0x9c59, 0x9c5a, 0x9ca0, 0xaf8},
};
static mm_layout_t g_mmFound;                 // what mm_derive worked out
static const mm_layout_t *g_mmL = &g_mmLayouts[0];

static int mm_sections(HMODULE m)
{
	uint8_t *b = (uint8_t *)m;
	const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)b;
	const IMAGE_NT_HEADERS64 *nt = (const IMAGE_NT_HEADERS64 *)(b + dos->e_lfanew);
	const IMAGE_SECTION_HEADER *s = IMAGE_FIRST_SECTION(nt);
	g_mm.base = b;
	for (int i = 0; i < nt->FileHeader.NumberOfSections; i++) {
		mm_sec sec = {b + s[i].VirtualAddress, s[i].Misc.VirtualSize};
		if (memcmp(s[i].Name, ".text", 6) == 0)
			g_mm.text = sec;
		else if (memcmp(s[i].Name, ".rdata", 7) == 0)
			g_mm.rdata = sec;
		else if (memcmp(s[i].Name, ".data", 6) == 0)
			g_mm.data = sec;
	}
	return g_mm.text.p && g_mm.rdata.p && g_mm.data.p;
}

static uint8_t *mm_find(mm_sec s, const void *pat, size_t len)
{
	for (size_t i = 0; i + len <= s.n; i++)
		if (s.p[i] == *(const uint8_t *)pat && memcmp(s.p + i, pat, len) == 0)
			return s.p + i;
	return NULL;
}

static int mm_in(mm_sec s, const void *a)
{
	return (const uint8_t *)a >= s.p && (const uint8_t *)a < s.p + s.n;
}

/** Primary vftable of a class from its RTTI name (".?AV<class>@@"). */
static void **mm_rtti_vtable(const char *name)
{
	const uint8_t *nm = mm_find(g_mm.data, name, strlen(name) + 1);
	if (!nm)
		return NULL;
	const uint32_t td = (uint32_t)(nm - 0x10 - g_mm.base);
	for (size_t i = 0; i + 0x18 <= g_mm.rdata.n; i += 4) {
		const uint32_t *col = (const uint32_t *)(g_mm.rdata.p + i);
		if (col[0] != 1 || col[1] != 0 || col[3] != td || col[5] != (uint32_t)((uint8_t *)col - g_mm.base))
			continue;
		for (size_t k = 0; k + 8 <= g_mm.rdata.n; k += 8)
			if (*(void **)(g_mm.rdata.p + k) == (void *)col)
				return (void **)(g_mm.rdata.p + k + 8);
	}
	return NULL;
}

/** Start of the function containing an address (primary entry when the code is split). */
static uint8_t *mm_func_start(const void *a)
{
	DWORD64 ib = 0;
	PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry((DWORD64)a, &ib, NULL);
	for (int guard = 0; rf && guard < 8; guard++) {
		const uint8_t *ui = (const uint8_t *)(ib + rf->UnwindData);
		if (!((ui[0] >> 3) & 4)) // not UNW_FLAG_CHAININFO
			break;
		rf = (PRUNTIME_FUNCTION)(ui + 4 + ((ui[2] + 1) & ~1) * 2);
	}
	return rf ? (uint8_t *)(ib + rf->BeginAddress) : NULL;
}

/** Module facts: vftables, the Modes handler and the dispatcher (its vftable slot). */
static int mm_locate(void)
{
	HMODULE m = GetModuleHandleA("SurfaceDriver_App.dll");
	if (!m || !mm_sections(m)) {
		snprintf(g_mm.why, sizeof g_mm.why, "SurfaceDriver_App.dll not loaded");
		return 0;
	}
	g_mm.vtable = mm_rtti_vtable(".?AVWCMapperOverview_App@@");
	static const char *const kinds[] = {".?AVWCMapperOverview_App_LV@@", ".?AVWCMapperOverview_App_MR@@",
					    ".?AVWCMapperOverview_App_SGStudio@@"};
	g_mm.nVtables = 0;
	for (int k = 0; k < 3; k++)
		if ((g_mm.vtables[g_mm.nVtables] = mm_rtti_vtable(kinds[k])) != NULL)
			g_mm.nVtables++;
	if (g_mm.vtable)
		g_mm.vtables[g_mm.nVtables++] = g_mm.vtable;
	g_mm.recVtable = mm_rtti_vtable(".?AUrecord_ovv_modes_presets@SchemaTypes@MixerDataLayer@@");
	if (!g_mm.vtable) {
		snprintf(g_mm.why, sizeof g_mm.why, "no WCMapperOverview_App vftable");
		return 0;
	}
	static const char tag[] = "WCMapperOverview_App::MapSurfaceEventToMappingStates_Modes_LoadPreset";
	const uint8_t *str = mm_find(g_mm.rdata, tag, sizeof tag);
	if (!str) {
		snprintf(g_mm.why, sizeof g_mm.why, "no Modes_LoadPreset string");
		return 0;
	}
	const uint8_t *t = g_mm.text.p;
	for (size_t i = 0; i + 7 <= g_mm.text.n && !g_mm.modes; i++)
		if ((t[i] == 0x48 || t[i] == 0x4c) && t[i + 1] == 0x8d && (t[i + 2] & 0xc7) == 0x05 &&
		    t + i + 7 + *(const int32_t *)(t + i + 3) == str)
			g_mm.modes = mm_func_start(t + i);
	if (!g_mm.modes) {
		snprintf(g_mm.why, sizeof g_mm.why, "no Modes handler");
		return 0;
	}
	for (size_t i = 0; i + 5 <= g_mm.text.n && !g_mm.dispatch; i++) {
		if (t[i] != 0xe8 || t + i + 5 + *(const int32_t *)(t + i + 1) != g_mm.modes)
			continue;
		uint8_t *f = mm_func_start(t + i);
		for (int k = 0; f && k < 160 && mm_in(g_mm.rdata, g_mm.vtable + k); k++)
			if (g_mm.vtable[k] == f) {
				g_mm.dispatch = f;
				g_mm.slot = k;
				break;
			}
	}
	if (!g_mm.dispatch) {
		snprintf(g_mm.why, sizeof g_mm.why, "no dispatcher in the vftable");
		return 0;
	}
	return 1;
}

static int mm_is_vtable(const void *v)
{
	for (int k = 0; k < g_mm.nVtables; k++)
		if (v == (const void *)g_mm.vtables[k])
			return 1;
	return 0;
}

static int mm_valid_l(const uint8_t *o, const mm_layout_t *l)
{
	// Two secondary vftables right after the view selection (sel + 8, sel + 0x10 = vt2) in both layouts:
	// one build's object never fits the other's offsets.
	__try {
		return mm_is_vtable(*(void *const *)o) && mm_in(g_mm.rdata, *(void *const *)(o + l->vt2)) &&
		       mm_in(g_mm.rdata, *(void *const *)(o + l->sel + 8)) &&
		       *(void *const *)(o + l->db) != NULL && mm_in(g_mm.text, (*(void *const *const *)o)[g_mm.slot]);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return 0;
	}
}

static int mm_valid(const uint8_t *o)
{
	return mm_valid_l(o, g_mmL);
}

/** The view a mapper drives: its InterMapper surface (+0xf0: 0 Mixer 1, 1 Mixer 2, 27 All), trusted only
 *  when its view selection (0, 1, 10) agrees (both seen in eMotion LV1 v17). -1 = unknown. */
static int mm_view_l(const uint8_t *o, const mm_layout_t *l)
{
	__try {
		const int32_t surface = *(const int32_t *)(o + 0xf0), selection = *(const int32_t *)(o + l->sel);
		if ((surface == 0 && selection == 0) || (surface == 1 && selection == 1) || (surface == 27 && selection == 10))
			return surface;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
	}
	return -1;
}

static int g_mmPicked; // the scan has chosen g_mmL

// Candidates: objects that start with a mapper vftable, whose dispatcher slot is code and whose
// InterMapper surface (+0xf0) is a mixer view. The layout is worked out from them afterwards.
#define MM_MAX_CAND 16
static struct {
	uint8_t *p;
	size_t avail; // readable bytes from p (to the end of its memory region)
} g_mmCand[MM_MAX_CAND];
static int g_mmCands;

static void mm_scan_region(const uint8_t *p, size_t n)
{
	__try {
		for (size_t i = 0; i + 0x100 <= n && g_mmCands < MM_MAX_CAND; i += 8) {
			if (!mm_is_vtable(*(void *const *)(p + i)) || !mm_in(g_mm.text, (*(void *const *const *)(p + i))[g_mm.slot]))
				continue;
			const int32_t surface = *(const int32_t *)(p + i + 0xf0);
			if (surface != 0 && surface != 1 && surface != 27)
				continue;
			g_mmCand[g_mmCands].p = (uint8_t *)p + i;
			g_mmCand[g_mmCands++].avail = n - i;
		}
	} __except (EXCEPTION_EXECUTE_HANDLER) {
	}
}

/** The most common value in v[0..n), 0 when there is none or a tie. */
static unsigned mm_vote(const unsigned *v, int n)
{
	unsigned best = 0;
	int bestN = 0, tie = 0;
	for (int i = 0; i < n; i++) {
		int c = 0;
		for (int k = 0; k < n; k++)
			c += v[k] == v[i];
		if (c > bestN) {
			best = v[i];
			bestN = c;
			tie = 0;
		} else if (c == bestN && v[i] != best) {
			tie = 1;
		}
	}
	return tie ? 0 : best;
}

/** Where the data layer sits and which of its calls loads a record: around every place the code
 *  builds an ovv_modes_presets record (lea r, [its vftable]), the mapper member loaded into rcx just
 *  before (mov rcx, [reg + disp32]) and the first call through a vftable just after (call [rax + disp32]). */
static void mm_names_from_code(unsigned *db, unsigned *names)
{
	unsigned dbs[32], calls[32];
	int nd = 0, nc = 0;
	const uint8_t *t = g_mm.text.p;
	if (!g_mm.recVtable)
		return;
	for (size_t i = 0x80; i + 0x130 <= g_mm.text.n; i++) {
		if (!((t[i] == 0x48 || t[i] == 0x4c) && t[i + 1] == 0x8d && (t[i + 2] & 0xc7) == 0x05 &&
		      t + i + 7 + *(const int32_t *)(t + i + 3) == (const uint8_t *)g_mm.recVtable))
			continue;
		for (size_t j = i - 0x80; j < i && nd < 32; j++) // mov rcx, qword [reg + disp32]
			if ((t[j] == 0x48 || t[j] == 0x49) && t[j + 1] == 0x8b && (t[j + 2] & 0xf8) == 0x88) {
				const size_t d = (t[j + 2] & 7) == 4 ? j + 4 : j + 3;
				const uint32_t v = *(const uint32_t *)(t + d);
				if (v >= 0x4000 && v < 0x10000)
					dbs[nd++] = v;
			}
		for (size_t j = i + 7; j < i + 0x120 && nc < 32; j++) // call qword [rax + disp32]
			if (t[j] == 0xff && t[j + 1] == 0x90) {
				const uint32_t v = *(const uint32_t *)(t + j + 2);
				if (v >= 0x100 && v < 0x4000 && !(v & 7))
					calls[nc++] = v;
				break;
			}
	}
	*db = mm_vote(dbs, nd);
	*names = mm_vote(calls, nc);
}

/** INPUTS / MIX: the view turns its MIX flag into the button to light (control 4 or 5):
 *  movzx eax, byte [reg + disp32] / neg al / sbb cx, cx / add cx, 5. The mode flag is the byte before. */
static unsigned mm_mix_from_code(void)
{
	const uint8_t *t = g_mm.text.p;
	unsigned found = 0;
	for (size_t i = 1; i + 16 <= g_mm.text.n; i++) {
		if (!(t[i] == 0x0f && t[i + 1] == 0xb6 && (t[i + 2] & 0xf8) == 0x80 && (t[i + 2] & 7) != 4 && t[i + 7] == 0xf6 &&
		      t[i + 8] == 0xd8 && t[i + 9] == 0x66 && t[i + 10] == 0x1b && t[i + 11] == 0xc9 && t[i + 12] == 0x66 &&
		      t[i + 13] == 0x83 && t[i + 14] == 0xc1 && t[i + 15] == 0x05))
			continue;
		const uint32_t v = *(const uint32_t *)(t + i + 3);
		if (found && found != v)
			return 0;
		found = v;
	}
	return found;
}

/** The view selection: the member that holds 0 / 1 / 10 in the mappers of Mixer 1 / 2 / All (+0xf0 =
 *  0 / 1 / 27), followed by two secondary vftables. Needs two views among the candidates. */
static unsigned mm_sel_from_mappers(void)
{
	unsigned best = 0;
	int bestN = 0, tie = 0;
	for (unsigned s = 0x4000; s < 0x10000; s += 4) {
		int n = 0, views = 0;
		__try {
			for (int c = 0; c < g_mmCands; c++) {
				const uint8_t *o = g_mmCand[c].p;
				if (s + 0x18 > g_mmCand[c].avail)
					continue;
				const int32_t surface = *(const int32_t *)(o + 0xf0), sel = *(const int32_t *)(o + s);
				if (sel != (surface == 27 ? 10 : surface) || !mm_in(g_mm.rdata, *(void *const *)(o + s + 8)) ||
				    !mm_in(g_mm.rdata, *(void *const *)(o + s + 0x10)))
					continue;
				n++;
				views |= surface == 0 ? 1 : surface == 1 ? 2 : 4;
			}
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			n = 0;
		}
		if (n < 2 || (views & (views - 1)) == 0) // at least two different views agree
			continue;
		if (n > bestN) {
			best = s;
			bestN = n;
			tie = 0;
		} else if (n == bestN) {
			tie = 1;
		}
	}
	return tie ? 0 : best;
}

/** Work the layout out (g_mmFound), 1 when every member was found. */
static int mm_derive(void)
{
	mm_layout_t l;
	memset(&l, 0, sizeof l);
	l.sel = mm_sel_from_mappers();
	mm_names_from_code(&l.db, &l.names);
	l.inMix = mm_mix_from_code();
	probe_log("MODES derived from eMotion: selection %#x, data layer %#x, names call %#x, MIX flag %#x", l.sel, l.db, l.names, l.inMix);
	if (!l.sel || !l.db || !l.names || !l.inMix)
		return 0;
	l.vt2 = l.sel + 0x10;
	l.inMode = l.inMix - 1;
	l.span = (l.inMix > l.sel + 0x18 ? l.inMix : l.sel + 0x18) + 0x40;
	strcpy_s(l.name, sizeof l.name, "found");
	for (size_t k = 0; k < sizeof g_mmLayouts / sizeof g_mmLayouts[0]; k++) {
		const mm_layout_t *o = &g_mmLayouts[k];
		if (o->db == l.db && o->sel == l.sel && o->inMix == l.inMix && o->names == l.names)
			snprintf(l.name, sizeof l.name, "found (= %s)", o->name);
	}
	g_mmFound = l;
	return 1;
}

// ── The views reached from eMotion's app object (light; the heap scan only when this finds nothing) ──
// MSVC's RTTI tells an object's class and where a vftable sits in it: the word before a vftable of
// SurfaceDriver_App points at its Complete Object Locator {1, offset of that vftable in the object,
// ..., type descriptor rva, ..., self rva}. So from the app object (WCRx_App, pointed to from the DLL's
// globals) the views are a few pointers away, interface pointers into a view included: a few MB read
// instead of eMotion's whole heap.
static const uint32_t *mm_col(const void *vt)
{
	if (!mm_in(g_mm.rdata, vt) || !mm_in(g_mm.rdata, (const uint8_t *)vt - 8))
		return NULL;
	const uint32_t *col = ((const uint32_t *const *)vt)[-1];
	if (!mm_in(g_mm.rdata, col) || !mm_in(g_mm.rdata, col + 6) || col[0] != 1 ||
	    col[5] != (uint32_t)((const uint8_t *)col - g_mm.base))
		return NULL;
	return col;
}

/** A class's type descriptor (rva) from its RTTI name, 0 when the DLL has none. */
static uint32_t mm_td(const char *name)
{
	const uint8_t *nm = mm_find(g_mm.data, name, strlen(name) + 1);
	return nm ? (uint32_t)(nm - 0x10 - g_mm.base) : 0;
}

/** Bytes readable from p within its memory region (private, committed, not a guard page), 0 = none.
 *  The last region is kept: most pointers land where the previous one did. */
static size_t mm_room(const uint8_t *p)
{
	static const uint8_t *lo, *hi;
	if (p >= lo && p < hi)
		return (size_t)(hi - p);
	MEMORY_BASIC_INFORMATION mbi;
	if (!VirtualQuery(p, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT || mbi.Type != MEM_PRIVATE ||
	    !(mbi.Protect & (PAGE_READWRITE | PAGE_READONLY)) || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
		return 0;
	lo = (const uint8_t *)mbi.BaseAddress;
	hi = lo + mbi.RegionSize;
	return (size_t)(hi - p);
}

#define MM_SEEN 65536 // open addressing, a search's visited pointers
static uintptr_t g_mmSeen[MM_SEEN];

static int mm_seen(uintptr_t q)
{
	size_t h = (size_t)((q >> 3) * 0x9e3779b97f4a7c15ull) & (MM_SEEN - 1);
	for (int probe = 0; probe < 64; probe++, h = (h + 1) & (MM_SEEN - 1)) {
		if (g_mmSeen[h] == q)
			return 1;
		if (!g_mmSeen[h]) {
			g_mmSeen[h] = q;
			return 0;
		}
	}
	return 1; // table full here: treat as seen (the budget ends the search anyway)
}

static void mm_cand_add(uint8_t *top)
{
	for (int c = 0; c < g_mmCands; c++)
		if (g_mmCand[c].p == top)
			return;
	const size_t room = mm_room(top);
	if (g_mmCands < MM_MAX_CAND && room >= 0x100) {
		g_mmCand[g_mmCands].p = top;
		g_mmCand[g_mmCands++].avail = room;
	}
}

/** Breadth first from the app object, at most 6 levels, 8 MB and 20000 objects; an object whose class
 *  is known reads 64 KB, others (containers) 4 KB. Fills the candidates like the heap scan does. */
static void mm_light_search(void)
{
	const uint32_t tdApp = mm_td(".?AVWCRx_App@@");
	const uint32_t tdMap[4] = {mm_td(".?AVWCMapperOverview_App_LV@@"), mm_td(".?AVWCMapperOverview_App_MR@@"),
				   mm_td(".?AVWCMapperOverview_App_SGStudio@@"), mm_td(".?AVWCMapperOverview_App@@")};
	if (!tdApp)
		return;
	memset(g_mmSeen, 0, sizeof g_mmSeen);
	static uintptr_t qa[4096], qb[4096];
	uintptr_t *frontier = qa, *next = qb;
	int nf = 0, nn = 0;
	__try {
		// The roots: the DLL's globals that point at the app object.
		const mm_sec d = g_mm.data;
		for (size_t i = 0; i + 8 <= d.n && nf < 16; i += 8) {
			const uintptr_t q = *(const uintptr_t *)(d.p + i);
			if (q < 0x10000 || q >= 0x7ffffffe0000ull || (q & 7) || mm_room((const uint8_t *)q) < 8)
				continue;
			const uint32_t *col = mm_col(*(void *const *)q);
			if (col && col[3] == tdApp && !mm_seen(q - col[1]))
				frontier[nf++] = q - col[1];
		}
	} __except (EXCEPTION_EXECUTE_HANDLER) {
	}
	int objects = 0;
	unsigned views = 0; // the mixer views among the candidates (+0xf0: 0, 1, 27 on 17.3 and 17.10): all three = done
	for (int depth = 0; depth < 6 && nf && g_mmCands < MM_MAX_CAND && views != 7; depth++) {
		nn = 0;
		for (int f = 0; f < nf && views != 7; f++) {
			const uint8_t *o = (const uint8_t *)frontier[f];
			__try {
				const int known = mm_col(*(void *const *)o) != NULL;
				size_t n = mm_room(o), want = known ? 0x10000 : 0x1000;
				if (n > want)
					n = want;
				if (!n || g_mm.scanned + n > (8u << 20) || ++objects > 20000)
					continue;
				g_mm.scanned += n;
				for (size_t i = 0; i + 8 <= n; i += 8) {
					const uintptr_t q = *(const uintptr_t *)(o + i);
					if (q < 0x10000 || q >= 0x7ffffffe0000ull || (q & 7) || mm_seen(q) || mm_room((const uint8_t *)q) < 8)
						continue;
					const uint32_t *col = mm_col(*(void *const *)q);
					if (col && (col[3] == tdMap[0] || col[3] == tdMap[1] || col[3] == tdMap[2] || col[3] == tdMap[3])) {
						uint8_t *top = (uint8_t *)(q - col[1]); // a view, or an interface pointer into one
						if (mm_room(top) >= 8 && mm_is_vtable(*(void *const *)top)) {
							mm_cand_add(top);
							if (mm_room(top) >= 0xf4) {
								const int32_t v = *(const int32_t *)(top + 0xf0);
								views |= v == 0 ? 1u : v == 1 ? 2u : v == 27 ? 4u : 0u;
							}
							if (nn < 4096 && !mm_seen((uintptr_t)top + 1)) // its peers too (the other mixer, the All page)
								next[nn++] = (uintptr_t)top;
						}
					} else if (nn < 4096) {
						next[nn++] = q;
					}
				}
			} __except (EXCEPTION_EXECUTE_HANDLER) {
			}
		}
		uintptr_t *t = frontier;
		frontier = next;
		next = t;
		nf = nn;
	}
	probe_log("MODES light search from the app object: %d candidate(s)%s, %d object(s), %zu KB read", g_mmCands,
		  views == 7 ? " (Mixer 1, 2 and All: stopped)" : "", objects, g_mm.scanned >> 10);
}

/** The layout (worked out from eMotion, else a known build's; either only if a live mapper agrees with
 *  it: view and selection), then every candidate that fits it. */
static const mm_layout_t *mm_choose(void)
{
	const mm_layout_t *pick = NULL;
	const int derived = mm_derive();
	for (int k = -1; k < (int)(sizeof g_mmLayouts / sizeof g_mmLayouts[0]) && !pick; k++) {
		const mm_layout_t *l = k < 0 ? (derived ? &g_mmFound : NULL) : &g_mmLayouts[k];
		for (int c = 0; l && c < g_mmCands && !pick; c++)
			if (l->span <= g_mmCand[c].avail && mm_valid_l(g_mmCand[c].p, l) && mm_view_l(g_mmCand[c].p, l) >= 0)
				pick = l;
	}
	g_mm.count = 0;
	if (pick) {
		g_mmL = pick;
		g_mmPicked = 1;
		for (int c = 0; c < g_mmCands && g_mm.count < MODES_MAX_MAPPERS; c++)
			if (pick->span <= g_mmCand[c].avail && mm_valid_l(g_mmCand[c].p, pick)) {
				g_mm.view[g_mm.count] = mm_view_l(g_mmCand[c].p, pick);
				g_mm.inst[g_mm.count++] = g_mmCand[c].p;
			}
	}
	return pick;
}

static DWORD WINAPI mm_scan_thread(LPVOID unused)
{
	(void)unused;
	const ULONGLONG t0 = GetTickCount64();
	if (!g_mm.vtable && !mm_locate()) {
		probe_log("MODES %s", g_mm.why);
		InterlockedExchange((volatile LONG *)&g_mm.state, -1);
		return 0;
	}
	g_mm.count = 0;
	g_mmCands = 0;
	g_mmPicked = 0;
	g_mm.scanned = 0;
	cs_thread_low(1);
	// First the light way: from the app object (a few MB).
	mm_light_search();
	const mm_layout_t *pick = mm_choose();
	g_mm.light = pick && g_mm.count >= 2;
	if (!g_mm.light) {
		// Else eMotion's whole heap: lowest priority, a pause every 16 MB, regions too small for a view skipped.
		probe_log("MODES light search found %d view(s): searching the heap", g_mm.count);
		g_mm.count = 0;
		g_mmCands = 0;
		g_mmPicked = 0;
		g_mm.scanned = 0;
		MEMORY_BASIC_INFORMATION mbi;
		size_t sinceYield = 0;
		for (uint8_t *a = (uint8_t *)0x10000; a < (uint8_t *)0x7ffffffe0000 && VirtualQuery(a, &mbi, sizeof mbi);
		     a = (uint8_t *)mbi.BaseAddress + mbi.RegionSize) {
			if (mbi.State != MEM_COMMIT || mbi.Type != MEM_PRIVATE || !(mbi.Protect & PAGE_READWRITE) ||
			    (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || mbi.RegionSize < 0x8000)
				continue;
			mm_scan_region((const uint8_t *)mbi.BaseAddress, mbi.RegionSize);
			g_mm.scanned += mbi.RegionSize;
			if ((sinceYield += mbi.RegionSize) >= (16u << 20)) {
				sinceYield = 0;
				Sleep(1);
			}
		}
		pick = mm_choose();
	}
	g_mm.scanMs = GetTickCount64() - t0;
	probe_log("MODES base %p vftable %p (slot %d -> %p, Modes %p) record vftable %p: %d candidate(s), %d mapper(s) in %llu ms (%s), layout %s",
		  g_mm.base, (void *)g_mm.vtable, g_mm.slot, g_mm.dispatch, g_mm.modes, (void *)g_mm.recVtable, g_mmCands, g_mm.count,
		  (unsigned long long)g_mm.scanMs, g_mm.light ? "from the app object" : "heap scan", pick ? pick->name : "none");
	for (int i = 0; i < g_mm.count; i++)
		probe_log("MODES mapper %d @ %p view %d vftable %p slot -> %p", i, (void *)g_mm.inst[i], g_mm.view[i],
			  *(void **)g_mm.inst[i], (*(void ***)g_mm.inst[i])[g_mm.slot]);
	snprintf(g_mm.why, sizeof g_mm.why, g_mm.count ? "ok" : !g_mmCands ? "no mapper objects found" : "no layout fits this eMotion");
	g_mm.failed = !g_mm.count; // a failed search waits before the next one (mm_scan_start)
	g_mm.failAt = GetTickCount64();
	InterlockedExchange((volatile LONG *)&g_mm.state, g_mm.count ? 2 : -1);
	return 0;
}

/** Find the mappers in the background (never on the GUI or heartbeat thread: it reads the whole heap). */
static void mm_scan_start(void)
{
	// The module asks every 15 s: after a search that found nothing, the next one waits 5 minutes.
	if (g_mm.state == -1 && g_mm.failed && GetTickCount64() - g_mm.failAt < 300000)
		return;
	if (InterlockedCompareExchange((volatile LONG *)&g_mm.state, 1, 0) != 0 &&
	    InterlockedCompareExchange((volatile LONG *)&g_mm.state, 1, -1) != -1 &&
	    InterlockedCompareExchange((volatile LONG *)&g_mm.state, 1, 2) != 2)
		return;
	HANDLE h = CreateThread(NULL, 0, mm_scan_thread, NULL, 0, NULL);
	if (h)
		CloseHandle(h);
	else
		InterlockedExchange((volatile LONG *)&g_mm.state, -1);
}

/** GUI thread: hand mapper i a Modes panel event (control 0x1b + n: preset n; 4 INPUTS, 5 MIX; type 5 =
 *  button, value 1 = down, 0 = up). 0 ok, <0 error. */
int cs_modes_event(int i, int control, int type, double value)
{
	if (g_mm.state != 2 || i < 0 || i >= g_mm.count || control < 0 || control > 0x23 || !g_mm.dispatch)
		return -1;
	uint8_t *o = g_mm.inst[i];
	if (!mm_valid(o)) { // the views were rebuilt (another session): look for them again
		probe_log("MODES mapper %d gone: searching again", i);
		g_mm.failed = 0;
		InterlockedExchange((volatile LONG *)&g_mm.state, -1);
		mm_scan_start();
		return -3;
	}
	static uint8_t ev[0x200];
	memset(ev, 0, sizeof ev);
	*(int16_t *)(ev + 0x20) = 2;                    // section: Modes
	*(uint16_t *)(ev + 0x22) = (uint16_t)control;   // control: preset button, INPUTS / MIX…
	*(int16_t *)(ev + 0x2c) = (int16_t)type;        // event: 5 = button
	*(double *)(ev + 0x38) = value;                 // 1 down, 0 up
	typedef uint64_t(__fastcall * dispatch_fn)(void *, void *);
	int rc = 0;
	__try {
		((dispatch_fn)(*(void ***)o)[g_mm.slot])(o, ev);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		rc = -2;
	}
	probe_log("MODES event mapper %d control %d type %d value %g -> %d (view %d)", i, control, type, value, rc, g_mm.view[i]);
	return rc;
}

/** A click: button down, then up (a view applies some changes, INPUTS / MIX among them, on the next event). */
int cs_modes_press(int i, int control)
{
	const int rc = cs_modes_event(i, control, 5, 1.0);
	return rc ? rc : cs_modes_event(i, control, 5, 0.0);
}

int cs_modes_dispatch(int i, int preset)
{
	if (preset < 1 || preset > 8 || i < 0 || i >= g_mm.count)
		return -1;
	cs_vs_expect(g_mm.view[i], preset); // the view state that follows tells where it keeps the preset
	// A preset button loads on any button event (down or up): down only.
	return cs_modes_event(i, 0x1b + preset, 5, 1.0);
}

/** A mixer view's INPUT / MIX layers (80-channel mode): *active = the mode is on, *mix = MIX shown.
 *  From its mapper (mm_layout_t.inMode / inMix). 0 when known. */
static int mm_mix_layer(int view, int *active, int *mix)
{
	for (int i = 0; i < g_mm.count; i++) {
		if (g_mm.view[i] != view || !mm_valid(g_mm.inst[i]))
			continue;
		__try {
			*active = g_mm.inst[i][g_mmL->inMode] != 0;
			*mix = g_mm.inst[i][g_mmL->inMix] != 0;
			return 0;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			return -1;
		}
	}
	return -1;
}

/** GUI thread: the session's preset names through mapper i's data layer. Returns how many were read. */
int cs_modes_names(int i, char names[8][64])
{
	if (g_mm.state != 2 || i < 0 || i >= g_mm.count || !g_mm.recVtable || !mm_valid(g_mm.inst[i]))
		return -1;
	int got = 0;
	__try {
		void **db = *(void ***)(g_mm.inst[i] + g_mmL->db);
		typedef void **(__fastcall * acc_fn)(void *, int);
		void **acc = ((acc_fn)(*(void ***)db)[1])(db, 1);
		if (!acc)
			return -2;
		typedef char(__fastcall * load_fn)(void *, void *, int);
		load_fn load = (load_fn)(*(void ***)acc)[g_mmL->names / 8];
		for (int id = 1; id <= 8; id++) {
			static uint8_t rec[0x80];
			memset(rec, 0, sizeof rec);
			*(void ***)rec = g_mm.recVtable;
			*(int32_t *)(rec + 8) = -100;
			*(uint64_t *)(rec + 0x28) = 0xf; // empty std::string: inline buffer, capacity 15
			names[id - 1][0] = 0;
			if (!load(acc, rec, id))
				continue;
			const uint64_t len = *(const uint64_t *)(rec + 0x20), cap = *(const uint64_t *)(rec + 0x28);
			const char *s = cap > 15 ? *(const char *const *)(rec + 0x10) : (const char *)(rec + 0x10);
			if (len < 64 && readable(s, (size_t)len + 1)) {
				memcpy(names[id - 1], s, (size_t)len);
				names[id - 1][len] = 0;
				got++;
			} // a long name's heap buffer is left to eMotion's allocator (never freed here: a few bytes)
		}
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return -3;
	}
	return got;
}

int cs_modes_count(void)
{
	return g_mm.state == 2 ? g_mm.count : 0;
}

int cs_modes_view_of(int i)
{
	return i >= 0 && i < g_mm.count ? g_mm.view[i] : -1;
}

/** The mapper driving a view (0 Mixer 1, 1 Mixer 2, 27 All); -1 when none is known. */
int cs_modes_mapper_for(int view)
{
	for (int i = 0; i < g_mm.count; i++)
		if (g_mm.view[i] == view)
			return i;
	return -1;
}
#endif

// Where the view state carries the current preset id: 0x3558 bytes on 17.3 (id at +0x3554), 0x3564 on
// 17.10 (+0x355e, then two new bytes). For another size: the member SurfaceDriver_App's code copies
// as a whole dword near the end (vs_preset_from_code), checked against the views' states; else learnt
// from the driver's own recalls (cs_modes_dispatch): the offset that held the recalled id each time.
#ifdef _WIN32
/** The view state's preset member from SurfaceDriver_App's code: among the last 0x10 bytes of a state
 *  of this size, the one member copied as a whole dword (mov r32, [reg + D] / mov [reg + D], r32 - the
 *  bytes before it are copied one by one). Seen on 17.3.108, 17.3.135 and 17.10.50. 0 = not found. */
static size_t vs_preset_from_code(size_t size)
{
	const uint8_t *t = NULL;
	size_t n = 0;
	if (!sda_text(&t, &n) || size < 0x20)
		return 0;
	int pairs[13] = {0}; // offsets size - 0x10 .. size - 4
	for (size_t i = 0; i + 12 <= n; i++) {
		if (t[i] != 0x8b || (t[i + 1] & 0xc0) != 0x80 || (t[i + 1] & 7) == 4 || t[i + 6] != 0x89)
			continue;
		const uint32_t d = *(const uint32_t *)(t + i + 2);
		if (d < size - 0x10 || d > size - 4 || (t[i + 7] & 0xc0) != 0x80 || ((t[i + 7] >> 3) & 7) != ((t[i + 1] >> 3) & 7) ||
		    *(const uint32_t *)(t + i + 8) != d)
			continue;
		pairs[d - (size - 0x10)]++;
	}
	size_t best = 0;
	int bestN = 0, tie = 0;
	for (int k = 0; k < 13; k++) {
		if (pairs[k] > bestN) {
			best = size - 0x10 + (size_t)k;
			bestN = pairs[k];
			tie = 0;
		} else if (pairs[k] && pairs[k] == bestN) {
			tie = 1;
		}
	}
	return tie ? 0 : best;
}

static DWORD WINAPI vs_code_thread(LPVOID param)
{
	cs_thread_low(1);
	const size_t size = (size_t)param;
	const ULONGLONG t0 = GetTickCount64();
	const size_t d = vs_preset_from_code(size);
	if (g_vs.size == size)
		g_vs.code = d;
	probe_log("MODES view state of %#zx bytes: SurfaceDriver_App's code points at +%#zx for the current preset (%llu ms, background)", size,
		  d, (unsigned long long)(GetTickCount64() - t0));
	return 0;
}

/** Read the view state's preset member from the code on a background thread (once per size). */
static void vs_code_start(size_t size)
{
	HANDLE h = CreateThread(NULL, 0, vs_code_thread, (LPVOID)size, 0, NULL);
	if (h)
		CloseHandle(h);
}
#endif

static size_t vs_preset_at(int view, const uint8_t *data, size_t size)
{
	const size_t known = size == 0x3558 ? 0x3554 : size == 0x3564 ? 0x355e : 0;
	if (known) {
		if (g_vs.size != size) { // a known build: the code is looked at too (background), only to report whether it agrees
			g_vs.size = size;
			g_vs.at = known;
			g_vs.code = 0;
#ifdef _WIN32
			vs_code_start(size);
#endif
		}
		return known;
	}
	if (size < 0x80)
		return 0;
	if (g_vs.size != size) {
		g_vs.size = size;
		g_vs.at = 0;
		g_vs.code = 0;
		g_vs.cand = ~0ull;
		g_vs.ids = 0;
#ifdef _WIN32
		vs_code_start(size); // sets g_vs.code from a background thread
#endif
	}
	if (!g_vs.at && g_vs.code) { // the member found in the code, once a view's state holds a preset id there
		int32_t v;
		memcpy(&v, data + g_vs.code, sizeof v);
		if (v >= 1 && v <= 8)
			g_vs.at = g_vs.code;
	}
	if (g_vs.at || g_vs.expect < 1 || view != g_vs.expectView || GetTickCount64() - g_vs.expectAt > 2000)
		return g_vs.at;
	uint64_t m = 0;
	for (int k = 0; k < 64; k++) {
		int32_t v;
		memcpy(&v, data + size - 4 - k, sizeof v);
		if (v == g_vs.expect)
			m |= 1ull << k;
	}
	g_vs.ids |= 1u << g_vs.expect;
	g_vs.expect = 0;
	g_vs.cand &= m;
	if (!g_vs.cand) { // nothing fits every recall: start again
		g_vs.cand = ~0ull;
		g_vs.ids = 0;
		return 0;
	}
	int nIds = 0;
	for (unsigned b = g_vs.ids; b; b &= b - 1)
		nIds++;
	if (nIds >= 2 && !(g_vs.cand & (g_vs.cand - 1))) {
		int k = 0;
		while (!(g_vs.cand >> k & 1))
			k++;
		g_vs.at = size - 4 - (size_t)k;
		probe_log("MODES view state of %#zx bytes: current preset learnt at +%#zx", size, g_vs.at);
	}
	return g_vs.at;
}

static void modes_from_state(int view, const uint8_t *data, size_t size)
{
	g_vs.seen = size;
	const size_t at = vs_preset_at(view, data, size);
	if (!at)
		return;
	int32_t id;
	memcpy(&id, data + at, sizeof id);
	const int preset = id;
	if (preset >= 1 && preset <= 8 && preset != g_modePreset[view]) {
		g_modePreset[view] = preset;
		net_broadcast("sig modePreset [%d,%d]", view, preset);
	}
	int active = 0, mix = 0;
#ifdef _WIN32
	const int known = g_mm.state == 2 && mm_mix_layer(view, &active, &mix) == 0;
#else
	const int known = cs_modes_mix_layer(view, &active, &mix) == 0;
#endif
	if (known && ((active << 1) | mix) != g_mixLayer[view]) {
		g_mixLayer[view] = (active << 1) | mix;
		net_broadcast("sig mixLayer [%d,%s,%s]", view, active ? "true" : "false", mix ? "true" : "false");
	}
}

/** The strips of the layer a mixer view displays (view 0 = Mixer 1, 1 = Mixer 2, -1 = the last
 *  one eMotion reported); -1 until eMotion sent one. *aux = the combined aux index when that
 *  view shows sends on fader, else -1. */
int cs_layout_strips(int *tt, int *track, int max, int *aux, int view)
{
	int n = -1;
	AcquireSRWLockShared(&g_layoutLock);
	const int v = view == 0 || view == 1 ? view : g_layout.view;
	*aux = g_layout.known && g_layout.flipKnown[v] ? g_layout.flipAux[v] : -1;
	if (g_layout.known) {
		const int l = g_layout.layer[v];
		n = g_layout.count[l] < max ? g_layout.count[l] : max;
		for (int i = 0; i < n; i++) {
			tt[i] = g_layout.tt[l][i];
			track[i] = g_layout.track[l][i];
		}
	}
	ReleaseSRWLockShared(&g_layoutLock);
	return n;
}

// Width / rotate / L-R arc / channel count per strip: read on the heartbeat when the overlay asks,
// then kept current from eMotion's control updates (raw values: rotate 0..1000 = -45..45 degrees,
// width 0..1000 = -1.4..1.4, arc ends 0..1000 = -100..100).
typedef struct {
	double width, rot, arcL, arcR;
	int known;
} pan_values_t;
static struct {
	pan_values_t out;  // output pan (g7)
	pan_values_t send; // pan of the send to g_panAux (g5 secType = aux): width c6, rotate c3, arc c4 / c5
	int chans;         // input channels, 0 = not read yet
	volatile LONG wanted;
} g_pan[PAN_TT][PAN_TRACKS];
static volatile LONG g_panWanted;
static volatile LONG g_panAux = -1; // the aux the send values are for

static int pan_slot_ok(int tt, int track)
{
	return tt >= 0 && tt < PAN_TT && track >= 0 && track < PAN_TRACKS;
}

static void pan_from_ctl(const uint8_t *m)
{
	const int32_t *i = (const int32_t *)m;
	const int tt = i[0x2c / 4], track = i[0x30 / 4], group = i[0x34 / 4], sec = i[0x38 / 4];
	if (i[0x3c / 4] != -1 || i[0x44 / 4] != 0 || !pan_slot_ok(tt, track))
		return;
	pan_values_t *pv;
	int cid = i[0x40 / 4];
	if (group == 7 && sec == -1)
		pv = &g_pan[tt][track].out;
	else if (group == 5 && sec >= 0 && sec == g_panAux) {
		pv = &g_pan[tt][track].send;
		cid -= 1; // the send's cids are the output's + 1
	} else
		return;
	if (cid < 2 || cid > 5)
		return;
	const double raw = *(const double *)(m + 0x48);
	if (!(raw >= 0 && raw <= 1000))
		return;
	if (cid == 2)
		pv->rot = raw / 1000.0 * 90.0 - 45.0;
	else if (cid == 5)
		pv->width = raw / 1000.0 * 2.8 - 1.4;
	else if (cid == 3)
		pv->arcL = raw / 1000.0 * 200.0 - 100.0;
	else
		pv->arcR = raw / 1000.0 * 200.0 - 100.0;
}

void cs_pan_request(const int *tt, const int *track, int n, int aux)
{
	if (aux != g_panAux) { // another aux: the send values held are not for it
		for (int a = 0; a < PAN_TT; a++)
			for (int b = 0; b < PAN_TRACKS; b++)
				g_pan[a][b].send.known = 0;
		InterlockedExchange(&g_panAux, aux);
	}
	for (int k = 0; k < n; k++)
		if (pan_slot_ok(tt[k], track[k]))
			InterlockedExchange(&g_pan[tt[k]][track[k]].wanted, 1);
	InterlockedExchange(&g_panWanted, 1);
}

int cs_pan_get(int tt, int track, int aux, double *width, double *rot, double *arcL, double *arcR, int *chans)
{
	if (!pan_slot_ok(tt, track) || (aux >= 0 && aux != g_panAux))
		return 0;
	const pan_values_t *pv = aux >= 0 ? &g_pan[tt][track].send : &g_pan[tt][track].out;
	*width = pv->width;
	*rot = pv->rot;
	*arcL = pv->arcL;
	*arcR = pv->arcR;
	*chans = g_pan[tt][track].chans;
	return *chans > 0 && pv->known;
}

void cs_pan_set_rot(int tt, int track, int aux, double deg)
{
	if (!pan_slot_ok(tt, track))
		return;
	if (aux < 0)
		g_pan[tt][track].out.rot = deg;
	else if (aux == g_panAux)
		g_pan[tt][track].send.rot = deg;
}

/** One read: kind 0 = a control value (mode 3 = real-world units), kind 2 = number of channels
 *  at a chain position (input = group 0 cid 8), as MyRemote's GetNumberOfChannels asks it. */
static int pan_query(int kind, int tt, int track, int group, int sec, int cid, double *out)
{
	static uint8_t c[0x1e0 + 64];
	memset(c, 0, sizeof c);
	*(uint32_t *)(c + 0x00) = kind == 2 ? 0x1e0 : CTL_SIZE;
	*(int32_t *)(c + 0x04) = kind == 2 ? -1 : 0;
	*(uint32_t *)(c + 0x20) = (uint32_t)kind;
	*(uint32_t *)(c + 0x24) = 0x20;
	*(int32_t *)(c + 0x2c) = tt;
	*(int32_t *)(c + 0x30) = track;
	*(int32_t *)(c + 0x34) = group;
	*(int32_t *)(c + 0x38) = sec;
	*(int32_t *)(c + 0x3c) = -1;
	*(int32_t *)(c + 0x40) = cid;
	if (kind == 2) {
		*(int32_t *)(c + 0x1d0) = -1;
		*(int32_t *)(c + 0x1d4) = -1;
		*(int32_t *)(c + 0x1d8) = 1;
	} else {
		*(int32_t *)(c + 0x44) = 3;
		*(double *)(c + 0x48) = -12345;
	}
	const intptr_t rc = ((host_fn)g_api[1])(g_core, c);
	*out = *(const double *)(c + 0x48);
	return rc == 0;
}

/** Read what the overlay asked for (heartbeat thread: the host API is safe here). */
static void pan_tick(void)
{
	if (!g_panWanted || !host_ok(1))
		return;
	InterlockedExchange(&g_panWanted, 0);
	for (int tt = 0; tt < PAN_TT; tt++)
		for (int track = 0; track < PAN_TRACKS; track++) {
			if (!InterlockedExchange(&g_pan[tt][track].wanted, 0))
				continue;
			double v = 0;
			if (pan_query(2, tt, track, 0, -1, 8, &v) && v >= 1 && v <= 8)
				g_pan[tt][track].chans = (int)v;
			// output (g7, cids 2-5) or the send to the aux on the faders (g5 secType = aux, cids 3-6)
			const int aux = g_panAux, group = aux >= 0 ? 5 : 7, d = aux >= 0 ? 1 : 0;
			pan_values_t *pv = aux >= 0 ? &g_pan[tt][track].send : &g_pan[tt][track].out;
			int ok = 1;
			if (pan_query(0, tt, track, group, aux, 5 + d, &v) && v >= -1.4 && v <= 1.4)
				pv->width = v;
			else
				ok = 0;
			if (pan_query(0, tt, track, group, aux, 2 + d, &v) && v >= -45 && v <= 45)
				pv->rot = v;
			else
				ok = 0;
			if (pan_query(0, tt, track, group, aux, 3 + d, &v) && v >= -100 && v <= 100)
				pv->arcL = v;
			if (pan_query(0, tt, track, group, aux, 4 + d, &v) && v >= -100 && v <= 100)
				pv->arcR = v;
			pv->known = ok;
		}
}

/** Send an InterMapper command (header: +0 size, +4 message, +8 source surface, +0xc destination)
 *  to eMotion's surfaces: a type-3 struct with the command in a WCStMemObj at +0x449, via c[6]. */
static intptr_t send_intermap(const uint8_t *cmd, size_t size, int *assignRc)
{
	static uint8_t env[0x461 + 64];
	memset(env, 0, sizeof env);
	*(uint32_t *)(env + 0x00) = 0x461;
	*(uint32_t *)(env + 0x04) = 3;
	*(uint32_t *)(env + 0x20) = 0xfbf;
	*(void **)(env + 0x24) = g_controller; // sender connector (not read by the core for 0xfbf)
	*(uint32_t *)(env + 0x34) = 1;
	*(uint16_t *)(env + 0x38) = 0x100;
	*(int32_t *)(env + 0x3a) = -1;
	*(uint16_t *)(env + 0x3e) = 0x100;
	*(int32_t *)(env + 0x40) = -1;
	void *mo = env + 0x449;
	g_moCtor(mo);
	*assignRc = g_moAssign(mo, (const char *)cmd, size);
	const intptr_t rc = ((host_fn)g_api[6])(g_core, env);
	g_moDtor(mo);
	return rc;
}

// ── Internal routes (Patch > Internal), as MyRemote's SetInternalAsgn / GetInternalAsgn build them ──
// A struct of type 1 (0xb0 bytes) through host api[2] (set) / api[3] (get), with two endpoints of
// 0x24 bytes {size 0x24, kind 2, tt, track, group, secType, secIdx, cid, extra}: the source at +0x2a
// and the destination at +0x4e. A set carries its routes as an array (pointer @+0x94, count @+0x9c)
// of entries holding the same two endpoints (+0x00 source, +0x24 destination) and the state (+0x4c);
// a get answers with the matching routes in that array (freed by the caller) and their count.
#define ROUTE_SIZE 0xb0
#define ROUTE_ENTRY 0x60

static void route_endpoint(uint8_t *e, int tt, int track, int group, int cid, int extra)
{
	*(uint32_t *)(e + 0x00) = 0x24;
	*(uint32_t *)(e + 0x04) = 2;
	*(int32_t *)(e + 0x08) = tt;
	*(int32_t *)(e + 0x0c) = track;
	*(int32_t *)(e + 0x10) = group;
	*(int32_t *)(e + 0x14) = -1;
	*(int32_t *)(e + 0x18) = -1;
	*(int32_t *)(e + 0x1c) = cid;
	*(int32_t *)(e + 0x20) = extra;
}

/** MyMon FUN_18002cd50 / FUN_18003e7f0: an empty route struct. */
static void route_init(uint8_t *r)
{
	memset(r, 0, ROUTE_SIZE + 16);
	*(uint32_t *)(r + 0x00) = ROUTE_SIZE;
	*(uint64_t *)(r + 0x04) = 1; // struct type 1 = route
	route_endpoint(r + 0x2a, -1, -1, -1, -1, -1);
	route_endpoint(r + 0x4e, -1, -1, 0, -1, 0);
	*(int64_t *)(r + 0x77) = -1;
	*(uint32_t *)(r + 0x8b) = 1;
	*(int32_t *)(r + 0x90) = -1;
	*(int64_t *)(r + 0xa4) = -1;
	*(int64_t *)(r + 0xa8) = -1;
}

/** MyMon FUN_180041400: the destination's extra field (2 for Links, mute groups and a few others). */
static int route_dst_extra(int dstTt)
{
	switch (dstTt) {
	case 0xc:
	case 0xd:
	case 0x10:
	case 0x11:
	case 0x15:
	case 0x18:
		return 2;
	default:
		return 0;
	}
}

/** routeget: 1 / 0 for a route source -> destination, -1 when the desk did not answer. */
static int route_get(int srcTt, int srcTrack, int dstTt, int dstTrack, intptr_t *rcOut)
{
	static uint8_t r[ROUTE_SIZE + 16];
	route_init(r);
	*(int32_t *)(r + 0x32) = srcTt;
	*(int32_t *)(r + 0x36) = srcTrack;
	*(int32_t *)(r + 0x56) = dstTt;
	*(int32_t *)(r + 0x5a) = dstTrack;
	*(int32_t *)(r + 0x6e) = route_dst_extra(dstTt);
	const intptr_t rc = ((host_fn)g_api[3])(g_core, r);
	*rcOut = rc;
	const int count = *(const int32_t *)(r + 0x9c);
	void *found = NULL;
	memcpy(&found, r + 0x94, sizeof found);
	if (found)
		free(found);
	return rc == 0 ? (count != 0) : -1;
}

/** routeset: the entry MyMon's SetInternalAsgn builds (the source's pick point depends on both types). */
static intptr_t route_set(int srcTt, int srcTrack, int dstTt, int dstTrack, int on)
{
	int group = -1, sub = -1, flag = 1;
	switch (dstTt) {
	case 0x0:
	case 0x8:
	case 0xa:
	case 0xe:
	case 0xf:
	case 0x10:
	case 0x11:
	case 0x12:
	case 0x15:
		group = 0;
		sub = 8;
		break;
	case 0x1:
	case 0x3:
	case 0x7:
		group = 7;
		sub = srcTt == 4 || srcTt == 5 ? 0 : 2;
		break;
	case 0x2:
	case 0x19:
		group = 7;
		sub = srcTt == 8 ? 2 : 0;
		flag = srcTt == 8;
		break;
	case 0x4:
	case 0x5:
	case 0x6:
	case 0xb:
	case 0x16:
		group = 7;
		sub = 0;
		break;
	case 0x13:
		group = 0x10;
		break;
	case 0x17:
		group = 7;
		sub = 2;
		break;
	default:
		group = -1;
		sub = -1;
		flag = -1;
		break;
	}
	static uint8_t entry[ROUTE_ENTRY];
	memset(entry, 0, sizeof entry);
	route_endpoint(entry + 0x00, srcTt, srcTrack, group, sub, flag);
	route_endpoint(entry + 0x24, dstTt, dstTrack, 0, -1, route_dst_extra(dstTt));
	entry[0x4c] = on ? 1 : 0;
	static uint8_t r[ROUTE_SIZE + 16];
	route_init(r);
	uint8_t *p = entry;
	memcpy(r + 0x94, &p, sizeof p);
	*(int32_t *)(r + 0x9c) = 1;
	return ((host_fn)g_api[2])(g_core, r);
}

// ---- the I/O patch, read the way MyRemote's DumpIOConnections does (MyMon 0x61010, GetIOEndpointInfo 0x61dc0):
// every assignment (the route struct with every filter "any", host api[3] = GetMixerAssignments) with a device end:
// track type 10 = a device's inputs (a source), 11 = a device's outputs (a destination). The caller hands over the list
// to fill (+0x94, room at +0xa0, MyMon: 0x800 entries): without it "any" answers nothing (2026-12-25, on the desk).
// A device end's track is a flat index: through the group counts of param 0x177f (-> group, index in it) into the device
// list of param 0x2329 (entry +4 = index in the group, +8 = group, +0x14 name, +0x87 MAC); its sub (+0x18) = the channel.
// The other end is a mixer track (type, track, leg); 18 = an external insert, used by the rack plugin INSM / INSS
// (its parameter 0 = the insert's number, "inserts"). The same constants in 17.3, 17.10.62 and 17.10.79. On the
// heartbeat, only when asked. The list is freed with free() as MyMon does (this DLL is /MD: the same CRT).
#define PATCH_DEVLIST_SIZE 0x71a54
#define PATCH_DEV_REC 0x978
#define PATCH_DEV_MAX 64
#define PATCH_DEV_LIST (4 + PATCH_DEV_MAX * PATCH_DEV_REC)
#define PATCH_ROUTE_REC 0x61
#define PATCH_ROUTE_ROOM 0x800
static uint8_t g_patchGroups[0x200];
static uint8_t *g_patchDevs; // the 0x2329 struct while a dump runs

static void patch_text(char *out, size_t cap, const char *s, size_t max)
{
	size_t n = 0;
	for (; n + 1 < cap && n < max && s[n]; n++)
		out[n] = ((unsigned char)s[n] < 32 || s[n] == 127) ? ' ' : s[n];
	out[n] = 0;
}

/** A track's colour as 0xRRGGBB (group 18, its text), -1 when it has none. */
static long patch_colour(int tt, int track)
{
	char t[0x81];
	probe_text(tt, track, 18, -1, -1, t, sizeof t);
	return t[0] >= '0' && t[0] <= '9' ? strtol(t, NULL, 10) & 0xffffff : -1;
}

/** The device list entry of a flat device index (MyMon FUN_180124da0 + the match in GetIOEndpointInfo), NULL = none. */
static const uint8_t *patch_device(int flat)
{
	const uint8_t *groups = g_patchGroups + 0x35, *devs = g_patchDevs + 0x35;
	uint32_t ng = *(const uint32_t *)groups, nd = *(const uint32_t *)devs, start = 0;
	if (ng > 64)
		ng = 64;
	if (nd > PATCH_DEV_MAX)
		nd = PATCH_DEV_MAX;
	for (uint32_t g = 0; g < ng; g++) {
		const uint32_t n = *(const uint32_t *)(groups + 4 + 4 * g);
		if ((uint32_t)flat < start + n) {
			for (uint32_t k = 0; k < nd; k++) {
				const uint8_t *e = devs + 4 + (size_t)k * PATCH_DEV_REC;
				if (*(const uint32_t *)(e + 8) == g && *(const uint32_t *)(e + 4) == (uint32_t)flat - start)
					return e;
			}
			return NULL;
		}
		start += n;
	}
	return NULL;
}

/** One end: "io <mac|?> <channel> <flat device index> <device name>" or "t<type> <track> <leg> <0xRRGGBB|-1> <name>",
    tab separated, everything 0-based. */
static void patch_endpoint(const uint8_t *ep, char *out, size_t cap)
{
	const int tt = *(const int32_t *)(ep + 0x08), track = *(const int32_t *)(ep + 0x0c), ch = *(const int32_t *)(ep + 0x18);
	char raw[0x81], name[0x81], mac[0x40] = "?";
	probe_text(tt, track, 8, -1, -1, raw, sizeof raw);
	patch_text(name, sizeof name, raw, sizeof raw);
	if (tt == 10 || tt == 11) {
		const uint8_t *e = patch_device(track);
		if (e) {
			patch_text(mac, sizeof mac, (const char *)e + 0x87, 0x3f);
			if (!name[0])
				patch_text(name, 0x74, (const char *)e + 0x14, 0x73);
		}
		sprintf_s(out, cap, "io\t%s\t%d\t%d\t%s", mac[0] ? mac : "?", ch, track, name);
		return;
	}
	sprintf_s(out, cap, "t%d\t%d\t%d\t%ld\t%s", tt, track, ch, tt == 18 ? -1L : patch_colour(tt, track), name);
}

/** The connections with a device end that match the filters (-1 = any); returns how many were sent. */
static int patch_query(unsigned client, int srcTt, int dstTt, uint32_t *got, intptr_t *rc)
{
	static uint8_t r[ROUTE_SIZE + 16];
	route_init(r);
	*(int32_t *)(r + 0x32) = srcTt;
	*(int32_t *)(r + 0x56) = dstTt;
	uint8_t *room = (uint8_t *)malloc((size_t)PATCH_ROUTE_ROOM * PATCH_ROUTE_REC);
	if (!room)
		return 0;
	memset(room, 0, (size_t)PATCH_ROUTE_ROOM * PATCH_ROUTE_REC);
	for (int i = 0; i < PATCH_ROUTE_ROOM; i++) { // MyMon FUN_18003d330
		uint8_t *e = room + (size_t)i * PATCH_ROUTE_REC;
		route_endpoint(e, -1, -1, -1, -1, -1);
		route_endpoint(e + 0x24, -1, -1, 0, -1, 0);
		*(int64_t *)(e + 0x4d) = -1;
	}
	memcpy(r + 0x94, &room, sizeof room);
	*(uint32_t *)(r + 0xa0) = PATCH_ROUTE_ROOM;
	*rc = ((host_fn)g_api[3])(g_core, r);
	uint8_t *list = NULL;
	memcpy(&list, r + 0x94, sizeof list); // (eMotion may have put a larger one there)
	const uint32_t n = *(const uint32_t *)(r + 0x9c), cap = *(const uint32_t *)(r + 0xa0);
	*got = n;
	int out = 0;
	if (*rc == 0 && list && n <= cap && n && readable(list, (size_t)n * PATCH_ROUTE_REC)) {
		for (uint32_t i = 0; i < n; i++) {
			const uint8_t *e = list + (size_t)i * PATCH_ROUTE_REC;
			const int st = *(const int32_t *)(e + 0x08), dt = *(const int32_t *)(e + 0x24 + 0x08);
			if ((e[0x48] & 1) || (st != 10 && st != 11 && dt != 10 && dt != 11))
				continue;
			char a[300], b[300];
			patch_endpoint(e, a, sizeof a);
			patch_endpoint(e + 0x24, b, sizeof b);
			net_reply(client, "pc\t%s\t%s", a, b);
			out++;
		}
	}
	if (list)
		free(list);
	return out;
}

/** "patch": "pc<TAB><source end><TAB><destination end>" lines, then "ok patch <n> ver=<patchver> ...". */
static void patch_dump(unsigned client, int devices)
{
	if (!host_ok(1) || !host_ok(3) || !host_ok(5)) {
		net_reply(client, "err no-host patch");
		return;
	}
	const LONG ver = g_patchVer; // (before reading: a change meanwhile makes the client read again)
	memset(g_patchGroups, 0, sizeof g_patchGroups);
	*(uint64_t *)(g_patchGroups + 0x04) = 2; // struct type 2 = mixer param (MyMon FUN_18010dd70)
	*(uint32_t *)(g_patchGroups + 0x28) = 0x177f;
	*(int32_t *)(g_patchGroups + 0x2c) = -1;
	g_patchGroups[0x34] = 1;
	const intptr_t rcG = ((host_fn)g_api[5])(g_core, g_patchGroups);
	uint8_t *dl = (uint8_t *)calloc(1, PATCH_DEVLIST_SIZE + 64);
	if (!dl) {
		net_reply(client, "err memory patch");
		return;
	}
	*(uint64_t *)(dl + 0x04) = 2; // MyMon FUN_18010f690 + FUN_180125980 (x3 lists)
	*(uint32_t *)(dl + 0x28) = 0x2329;
	*(int32_t *)(dl + 0x2c) = -1;
	dl[0x34] = 1;
	for (int l = 0; l < 3; l++)
		for (int k = 0; k < PATCH_DEV_MAX; k++) {
			uint8_t *e = dl + 0x35 + (size_t)l * PATCH_DEV_LIST + 4 + (size_t)k * PATCH_DEV_REC;
			*(int32_t *)(e + 0x00) = -1;
			*(int64_t *)(e + 0x04) = -1;
			*(int64_t *)(e + 0x0c) = -1;
		}
	dl[0x71a53] = 1;
	const intptr_t rcD = ((host_fn)g_api[5])(g_core, dl);
	g_patchDevs = dl;
	uint32_t n = 0, n2 = 0;
	intptr_t rcR = 0, rc2 = 0;
	int out = 0, how = 0;
	if (devices) { // "patchdev": the device list itself, to check it against the desk
		uint32_t nd = *(const uint32_t *)(dl + 0x35);
		for (uint32_t k = 0; k < nd && k < PATCH_DEV_MAX; k++) {
			const uint8_t *e = dl + 0x39 + (size_t)k * PATCH_DEV_REC;
			char name[0x74], mac[0x40];
			patch_text(name, sizeof name, (const char *)e + 0x14, 0x73);
			patch_text(mac, sizeof mac, (const char *)e + 0x87, 0x3f);
			net_reply(client, "dev\t%u\t%d\t%d\t%s\t%s", k, *(const int32_t *)(e + 8), *(const int32_t *)(e + 4), mac, name);
		}
		const uint32_t *g = (const uint32_t *)(g_patchGroups + 0x35);
		net_reply(client, "devgroups %u: %u %u %u %u %u %u %u %u", g[0], g[1], g[2], g[3], g[4], g[5], g[6], g[7], g[8]);
		out = (int)nd;
	} else {
		out = patch_query(client, -1, -1, &n, &rcR);
		if (!out) { // nothing for "any": from the devices, then to them
			how = 1;
			out = patch_query(client, 10, -1, &n, &rcR);
			out += patch_query(client, -1, 11, &n2, &rc2);
		}
	}
	g_patchDevs = NULL;
	free(dl);
	net_reply(client, "ok %s %d ver=%ld how=%d n=%u/%u rc=%lld/%lld/%lld/%lld", devices ? "patchdev" : "patch", out, ver, how, n, n2,
		  (long long)rcG, (long long)rcD, (long long)rcR, (long long)rc2);
}

/** "inserts <type> <first> <count>": the external insert plugins in those tracks' racks (at most 16 tracks a time: 8
    reads each, plus 5 per insert found): "ins <type> <track> <slot> <insert, 0-based|-1> <0xRRGGBB|-1> <name>". */
static void patch_inserts(unsigned client, int tt, int first, int count)
{
	int found = 0;
	for (int tr = first; tr < first + count; tr++)
		for (int slot = 0; slot < 8; slot++) {
			char t[0x81], name[0x81];
			probe_text(tt, tr, 4, slot, 1, t, sizeof t);
			if (strncmp(t, "INS", 3) != 0)
				continue;
			static uint8_t c[CTL_SIZE + 64];
			memset(c, 0, sizeof c);
			*(uint32_t *)(c + 0x00) = CTL_SIZE;
			*(uint32_t *)(c + 0x24) = 0x20;
			*(int32_t *)(c + 0x2c) = tt;
			*(int32_t *)(c + 0x30) = tr;
			*(int32_t *)(c + 0x34) = 4;
			*(int32_t *)(c + 0x38) = slot;
			*(int32_t *)(c + 0x3c) = 0; // parameter 0: the insert's number, 1-based
			*(int32_t *)(c + 0x40) = 11;
			const int ok = ((host_fn)g_api[1])(g_core, c) == 0;
			probe_text(tt, tr, 8, -1, -1, t, sizeof t);
			patch_text(name, sizeof name, t, sizeof t);
			net_reply(client, "ins\t%d\t%d\t%d\t%d\t%ld\t%s", tt, tr, slot, ok ? (int)*(const double *)(c + 0x48) - 1 : -1, patch_colour(tt, tr), name);
			found++;
		}
	net_reply(client, "ok inserts %d %d %d %d", tt, first, count, found);
}

/** What the patch display shows beside the routes changed: a name, a colour, an insert plugin put in / taken out / set to
    another insert. Compared with what was seen last: selecting a channel sends its whole strip again. */
static void patch_seen(const uint8_t *m, double v, const char *txt)
{
	static uint32_t seen[26][128][18];
	const int tt = *(const int32_t *)(m + 0x2c), tr = *(const int32_t *)(m + 0x30), g = *(const int32_t *)(m + 0x34);
	const int slot = *(const int32_t *)(m + 0x38), sub = *(const int32_t *)(m + 0x3c), cid = *(const int32_t *)(m + 0x40);
	int k = -1;
	if (tt < 0 || tt > 25 || tr < 0 || tr > 127)
		return;
	if (g == 8 && cid == -1)
		k = 0;
	else if (g == 18 && cid == -1)
		k = 1;
	else if (g == 4 && slot >= 0 && slot < 8 && sub == -1 && cid == 1)
		k = 2 + slot;
	else if (g == 4 && slot >= 0 && slot < 8 && sub == 0 && cid == 11 && strncmp(txt, "EXT", 3) == 0)
		k = 10 + slot;
	if (k < 0)
		return;
	uint32_t h = 2166136261u;
	for (const char *q = txt; *q; q++)
		h = (h ^ (uint8_t)*q) * 16777619u;
	h = (h ^ (uint32_t)(int32_t)v) * 16777619u | 1u;
	if (k >= 2 && k < 10 && strncmp(txt, "INS", 3) != 0)
		h = 1; // any other plugin (or none): the same
	if (seen[tt][tr][k] == h)
		return;
	const int first = seen[tt][tr][k] == 0 && h == 1;
	seen[tt][tr][k] = h;
	if (!first)
		InterlockedIncrement(&g_patchVer);
}

static void run_user_key_function(const char *line, unsigned client)
{
	int action = 0, sel = -1, tt = -1, ti = -1, sender = -1;
	double value = 1;
	if (sscanf_s(line, "%*s %d %d %d %d %lf %d", &action, &sel, &tt, &ti, &value, &sender) < 4) {
		net_reply(client, "err syntax %s", line);
		return;
	}
	if (!host_ok(6) || !resolve_memobj()) {
		probe_log("CMD uk refused (core=%p)", g_core);
		net_reply(client, "err no-host %s", line);
		return;
	}
	static uint8_t cmd[0x134];
	memset(cmd, 0, sizeof cmd);
	*(uint32_t *)(cmd + 0x00) = 0x134;
	*(int32_t *)(cmd + 0x04) = 0x25;
	*(int32_t *)(cmd + 0x08) = sender;
	*(int32_t *)(cmd + 0x0c) = 5;
	*(double *)(cmd + 0x14) = value;
	*(int32_t *)(cmd + 0x9d) = action;
	*(int32_t *)(cmd + 0xa1) = sel;
	*(int32_t *)(cmd + 0xa5) = tt;
	*(int32_t *)(cmd + 0xa9) = ti;
	*(int32_t *)(cmd + 0x12f) = -1;

	int arc = 0;
	intptr_t rc = send_intermap(cmd, sizeof cmd, &arc);
	probe_log("CMD uk action=%d sel=%d tt=%d ti=%d value=%g sender=%d -> assign=%d rc=%lld", action, sel, tt, ti, value, sender, arc,
		  (long long)rc);
	net_reply(client, "ok fn %d %d %d %d rc=%lld", action, sel, tt, ti, (long long)rc);
}

// Display text of a WSMixerControl (+0x50), made safe for a one-line reply.
static void ctl_text(const uint8_t *ctl, char *out, size_t cap)
{
	size_t i = 0;
	for (; i + 1 < cap && i < 0x80; i++) {
		char ch = (char)ctl[0x50 + i];
		if (!ch)
			break;
		out[i] = (ch < 32 || ch == 127) ? ' ' : ch;
	}
	out[i] = 0;
}

// One command, on eMotion's driver thread. client 0 = command file (no reply).
//   set  <tt> <track> <group> <cid> <value> [flags]
//   setx <tt> <track> <group> <secType> <secIdx> <cid> <value> [flags]
//   get  <tt> <track> <group> <cid>
//   getx <tt> <track> <group> <secType> <secIdx> <cid>
//       -> val <tt> <track> <group> <secType> <secIdx> <cid> <rc> <value> <text>
//   fn   <action> <selectionIndex> <trackType> <trackIndex> [value] [sender]   (experimental)
//   dump <group> <cid>                                                         (debug)
// The WSMixerControl is always built from scratch: a struct copied from a display update
// is only echoed to the surfaces and never applied.
static void exec_line(const char *line, unsigned client)
{
	int tt = 0, tr = 0, grp = 0, cid = 0, sT = -1, sI = -1;
	double val = 0;
	unsigned flags = 0;
	// Research commands can write anything into eMotion: only with the verbose log on ([log] debug=1).
	if (!g_debug && !g_research &&
	    (strncmp(line, "raw ", 4) == 0 || strncmp(line, "qt ", 3) == 0 || strncmp(line, "fn ", 3) == 0 ||
	     strncmp(line, "uk ", 3) == 0 || strncmp(line, "dump ", 5) == 0 || strncmp(line, "imsend ", 7) == 0 ||
	     strncmp(line, "modes ", 6) == 0)) {
		net_reply(client, "err disabled (research command; needs [log] debug=1) %s", line);
		return;
	}
	// compat: what the driver worked out about this eMotion build, and how ("compat ..." lines, then "ok compat")
	if (strcmp(line, "compat") == 0) {
		const int base = aux_mon_base();
		net_reply(client, "compat emotion WavesLib %s, topology %d FX %d Monitors, driver %s", g_wavesVer[0] ? g_wavesVer : "?",
			  g_topoFx, g_topoMon, CS_VERSION);
		net_reply(client, "compat aux Monitors start at %d (%s)", base, g_monHow[0] ? g_monHow : "not known yet");
#ifdef _WIN32
		net_reply(client, "compat modes %s: layout %s, selection %#x, data layer %#x, names call %#x, INPUT/MIX %#x/%#x, %d mapper(s)",
			  g_mm.state == 2 ? "ok" : g_mm.state == 1 ? "searching" : g_mm.state == 0 ? "not searched yet" : g_mm.why,
			  g_mmPicked ? g_mmL->name : "none", g_mmL->sel, g_mmL->db, g_mmL->names, g_mmL->inMode, g_mmL->inMix, g_mm.count);
		net_reply(client, "compat modes search: %s, %llu ms, %llu KB read (background, lowest priority)%s",
			  g_mm.light ? "from the app object" : "heap scan", (unsigned long long)g_mm.scanMs, (unsigned long long)(g_mm.scanned >> 10),
			  g_mm.failed ? ", found nothing: next try 5 min after" : "");
#else
		char mi[320];
		cs_modes_info(mi, sizeof mi);
		net_reply(client, "compat modes (macOS, by symbol) %s", mi);
#endif
		if (!g_vs.seen)
			net_reply(client, "compat viewstate not received yet");
		else if (g_vs.seen == 0x3558 || g_vs.seen == 0x3564) {
			const size_t at = g_vs.seen == 0x3558 ? (size_t)0x3554 : (size_t)0x355e;
			if (g_vs.code)
				net_reply(client, "compat viewstate %#zx bytes: current preset at +%#zx (known build; the code points at +%#zx)", g_vs.seen, at,
					  g_vs.code);
			else
				net_reply(client, "compat viewstate %#zx bytes: current preset at +%#zx (known build)", g_vs.seen, at);
		} else
			net_reply(client, "compat viewstate %#zx bytes: current preset %s +%#zx", g_vs.seen,
				  !g_vs.at ? "not found yet, code points at" : g_vs.at == g_vs.code ? "found in the code at" : "learnt from recalls at",
				  g_vs.at ? g_vs.at : g_vs.code);
		net_reply(client, "ok compat");
		return;
	}
	// auxinfo -> val auxinfo <FX buses> <Monitors> <first Monitor in eMotion's combined aux index> <how it was found>
	if (strcmp(line, "auxinfo") == 0) {
		const int base = aux_mon_base();
		net_reply(client, "val auxinfo %d %d %d %s", g_topoFx, g_topoMon, base, g_monHow[0] ? g_monHow : "unknown");
		return;
	}
	// flip <view 0|1|27> <aux> <1|0>: sends on fader for Mixer 1 / 2 / the All page, without switching eMotion's
	// page (the Flip Sends user key does): the message the view itself announces flips with (msg 4:
	// +0x14 aux, +0x18 on), sent to the view, as surfaces linked to it do. <aux> = FX count + Monitor
	// (eMotion 17.3's combined index; renumbered for the running eMotion, see aux_mon_base).
	// flipto <view> <2 FX | 25 Mon> <0-based bus> <1|0>: the same by track type and bus.
	if (strncmp(line, "flip ", 5) == 0 || strncmp(line, "flipto ", 7) == 0) {
		const int byTrack = line[4] == 't';
		int view = -1, aux = -1, on = 0, type = -1, track = -1;
		const int ok = byTrack ? sscanf_s(line + 7, "%d %d %d %d", &view, &type, &track, &on) == 4 && (type == 2 || type == 25) &&
						 track >= 0 && track < 64
				       : sscanf_s(line + 5, "%d %d %d", &view, &aux, &on) >= 3 && aux >= 0 && aux <= 63;
		if (!ok || (view != 0 && view != 1 && view != 27)) {
			net_reply(client, "err syntax %s", line);
			return;
		}
		if (!host_ok(6) || !resolve_memobj()) {
			net_reply(client, "err no-host %s", line);
			return;
		}
		if (byTrack) {
			const int base = aux_mon_base();
			if (type == 25 && base < 0) {
				net_reply(client, "err aux-numbering-unknown %s", line);
				return;
			}
			aux = type == 2 ? track : base + track;
		} else {
			aux = aux_from_module(aux);
		}
		static uint8_t cmd[0x9d];
		memset(cmd, 0, sizeof cmd);
		*(uint32_t *)(cmd + 0x00) = sizeof cmd;
		*(int32_t *)(cmd + 0x04) = 4;
		*(int32_t *)(cmd + 0x08) = CS_SURFACE;
		*(int32_t *)(cmd + 0x0c) = view;
		*(int32_t *)(cmd + 0x14) = aux;
		*(int32_t *)(cmd + 0x18) = on ? 1 : 0;
		int arc = 0;
		const intptr_t rc = send_intermap(cmd, sizeof cmd, &arc);
		net_reply(client, "ok flip %d %d %d rc=%lld", view, aux, on ? 1 : 0, (long long)rc);
		return;
	}
	// key <ctrl|alt|shift> <1|0>: hold / release a modifier key on this computer (see keys_set).
	if (strncmp(line, "key ", 4) == 0) {
		char name[8] = "";
		int down = 0;
		const int k = sscanf_s(line + 4, "%7s %d", name CS_SZ(sizeof name), &down) == 2 ? key_index(name) : -1;
		if (k < 0) {
			net_reply(client, "err syntax %s", line);
			return;
		}
		if (!keys_set(k, down != 0, client)) {
			net_reply(client, "err key-unsupported %s", line);
			return;
		}
		net_reply(client, "ok key %s %d", g_keys[k].name, down ? 1 : 0);
		return;
	}
	// settext <tt> <track> <group> <secType> <secIdx> <cid> <text>: a control's text, e.g. a strip's name
	// (group 8, cid -1), the way MyRemote's SetTrackName does it (raw mode, value 0, text at +0x50).
	if (strncmp(line, "settext ", 8) == 0) {
		int tTt = 0, tTr = 0, tG = 0, tST = -1, tSI = -1, tCid = 0, used = 0;
		if (sscanf_s(line + 8, "%d %d %d %d %d %d %n", &tTt, &tTr, &tG, &tST, &tSI, &tCid, &used) < 6 || !used) {
			net_reply(client, "err syntax %s", line);
			return;
		}
		if (!host_ok(0)) {
			net_reply(client, "err no-host %s", line);
			return;
		}
		static uint8_t tc[CTL_SIZE + 64];
		memset(tc, 0, sizeof tc);
		*(uint32_t *)(tc + 0x00) = CTL_SIZE;
		*(uint32_t *)(tc + 0x24) = 0x20;
		*(int32_t *)(tc + 0x2c) = tTt;
		*(int32_t *)(tc + 0x30) = tTr;
		*(int32_t *)(tc + 0x34) = tG;
		*(int32_t *)(tc + 0x38) = send_sec_in(tG, tST);
		*(int32_t *)(tc + 0x3c) = tSI;
		*(int32_t *)(tc + 0x40) = tCid;
		strncpy_s((char *)tc + 0x50, 0x80, line + 8 + used, _TRUNCATE);
		tc[0x50 + 0x7f] = 0;
		const intptr_t rc = ((host_fn)g_api[0])(g_core, tc);
		probe_log("CMD settext tt=%d track=%d g=%d sT=%d sI=%d cid=%d '%s' -> rc=%lld", tTt, tTr, tG, tST, tSI, tCid, (const char *)tc + 0x50,
			  (long long)rc);
		net_reply(client, "ok settext %d %d %d %d %d %d rc=%lld", tTt, tTr, tG, tST, tSI, tCid, (long long)rc);
		return;
	}
	// scenes: the session's scene list, as MyRemote's GetSceneList reads it: mixer param 0 through host
	// api[5], up to 1000 entries of 0xa8 bytes from +0x39 (a WCFixedString of 0x7f chars each), count at
	// +0x35. Reply: "scene <index> <name>" lines, then "scenes <count> rc=<rc>".
	if (strcmp(line, "scenes") == 0) {
		if (!host_ok(5)) {
			net_reply(client, "err no-host %s", line);
			return;
		}
		enum { SCENES_SIZE = 0x2907d, SCENE_MAX = 1000, SCENE_REC = 0xa8 };
		static uint8_t sl[SCENES_SIZE + 64];
		memset(sl, 0, sizeof sl);
		*(uint64_t *)(sl + 0x04) = 2; // struct type 2 = mixer param
		*(uint32_t *)(sl + 0x28) = 0; // param 0 = scene list
		*(int32_t *)(sl + 0x2c) = -1;
		sl[0x34] = 1;
		for (int k = 0; k < SCENE_MAX; k++) {
			uint8_t *e = sl + 0x39 + (size_t)k * SCENE_REC;
			*(uint8_t **)(e + 0x00) = e + 0x18; // begin
			*(uint64_t *)(e + 0x08) = 0x7f;     // capacity
			*(uint8_t **)(e + 0x10) = e + 0x18; // end
			*(int64_t *)(e + 0x98) = -1;
			*(int64_t *)(e + 0xa0) = -1;
		}
		*(int32_t *)(sl + 0x29079) = -1;
		const intptr_t rc = ((host_fn)g_api[5])(g_core, sl);
		int count = *(const int32_t *)(sl + 0x35);
		if (count < 0 || count > SCENE_MAX)
			count = 0;
		for (int k = 0; k < count; k++) {
			const uint8_t *e = sl + 0x39 + (size_t)k * SCENE_REC;
			const char *name = *(const char *const *)e;
			if (!readable(name, 1))
				name = (const char *)e + 0x18;
			char clean[0x81];
			size_t n = 0;
			for (; n < 0x80 && name[n]; n++)
				clean[n] = (name[n] < 32 || name[n] == 127) ? ' ' : name[n];
			clean[n] = 0;
			net_reply(client, "scene %d %s", k, clean);
		}
		net_reply(client, "scenes %d rc=%lld", count, (long long)rc);
		return;
	}
	// immsg <dst view 0|1|27> <message> <value>: a button InterMapper command to a mixer view, as MyRemote
	// sends Spill (message 0xb, value 3 = toggle) and Link (message 6). Only those two messages.
	if (strncmp(line, "immsg ", 6) == 0) {
		int dst = -1, msg = -1;
		double imVal = 0;
		if (sscanf_s(line + 6, "%d %d %lf", &dst, &msg, &imVal) < 3 || (dst != 0 && dst != 1 && dst != 27) || (msg != 0xb && msg != 6)) {
			net_reply(client, "err syntax %s", line);
			return;
		}
		if (!host_ok(6) || !resolve_memobj()) {
			net_reply(client, "err no-host %s", line);
			return;
		}
		static uint8_t im[0x9d];
		memset(im, 0, sizeof im);
		*(uint32_t *)(im + 0x00) = sizeof im;
		*(int32_t *)(im + 0x04) = msg;
		*(int32_t *)(im + 0x08) = CS_SURFACE;
		*(int32_t *)(im + 0x0c) = dst;
		*(double *)(im + 0x14) = imVal;
		int arc = 0;
		const intptr_t rc = send_intermap(im, sizeof im, &arc);
		net_reply(client, "ok immsg %d %d %g rc=%lld", dst, msg, imVal, (long long)rc);
		return;
	}
	// uksurf <surface> <slot> <1|0>: press / release a user key of another eMotion surface the way that
	// surface does. 5 = MyRemote: its 16 user keys (0-based), as set up for MyRemote in eMotion.
	if (strncmp(line, "uksurf ", 7) == 0) {
		int surface = -1, slot = -1, down = 0;
		if (sscanf_s(line + 7, "%d %d %d", &surface, &slot, &down) < 3 || surface != 5 || slot < 0 || slot > 63) {
			net_reply(client, "err syntax %s", line);
			return;
		}
		cs_qt_userkey(surface, slot, down != 0, client);
		return;
	}
	// routeget <srcTt> <srcTrack> <dstTt> <dstTrack> -> route <src> <dst> <rc> <1|0|-1>
	// routeset <srcTt> <srcTrack> <dstTt> <dstTrack> <1|0> -> ok routeset … rc
	// Internal routes (Patch > Internal: groups, Links, mute group membership, LR / C / M, matrices).
	if (strncmp(line, "routeget ", 9) == 0 || strncmp(line, "routeset ", 9) == 0) {
		const int isSet = line[5] == 's';
		int sTt = -1, sTr = -1, dTt = -1, dTr = -1, on = 0;
		const int got = sscanf_s(line + 9, "%d %d %d %d %d", &sTt, &sTr, &dTt, &dTr, &on);
		if (got < 4 + isSet || sTt < 0 || sTt > 0x19 || dTt < 0 || dTt > 0x19 || sTr < 0 || dTr < 0) {
			net_reply(client, "err syntax %s", line);
			return;
		}
		if (!host_ok(isSet ? 2 : 3)) {
			net_reply(client, "err no-host %s", line);
			return;
		}
		if (isSet) {
			const intptr_t rc = route_set(sTt, sTr, dTt, dTr, on);
			probe_log("CMD routeset %d.%d -> %d.%d %d -> rc=%lld", sTt, sTr, dTt, dTr, on, (long long)rc);
			net_reply(client, "ok routeset %d %d %d %d %d rc=%lld", sTt, sTr, dTt, dTr, on ? 1 : 0, (long long)rc);
		} else {
			intptr_t rc = 0;
			const int state = route_get(sTt, sTr, dTt, dTr, &rc);
			net_reply(client, "route %d %d %d %d %lld %d", sTt, sTr, dTt, dTr, (long long)rc, state);
		}
		return;
	}
	// patch: the I/O patch (devices <-> mixer tracks, device to device) as MyRemote reads it - see patch_dump.
	// patchdev: its device list. inserts <type> <first> <count>: which tracks use the external inserts.
	// patchver: a number that changes when any of it does (cheap: poll it, then ask).
	if (strcmp(line, "patch") == 0 || strcmp(line, "patchdev") == 0) {
		patch_dump(client, line[5] == 'd');
		return;
	}
	if (strcmp(line, "patchver") == 0) {
		net_reply(client, "patchver %ld", g_patchVer);
		return;
	}
	if (strncmp(line, "inserts ", 8) == 0) {
		int iTt = -1, iFirst = -1, iCount = 0;
		if (sscanf_s(line + 8, "%d %d %d", &iTt, &iFirst, &iCount) < 3 || iTt < 0 || iTt > 25 || iFirst < 0 || iFirst > 127 ||
		    iCount < 1 || iCount > 16) {
			net_reply(client, "err syntax %s", line);
			return;
		}
		if (!host_ok(1)) {
			net_reply(client, "err no-host %s", line);
			return;
		}
		patch_inserts(client, iTt, iFirst, iCount);
		return;
	}
	// ukdata: the user key definitions eMotion announced (Qt signal userKeyDataNotified), as
	// "sig userKeyDataNotified [...]" lines, then "ukdata <count>".
	if (strcmp(line, "ukdata") == 0) {
		cs_qt_ukdata(client);
		return;
	}
	// appinfo: eMotion's version. page: the page eMotion shows (also sent as "sig pageShown" on a change).
	if (strcmp(line, "appinfo") == 0) {
		cs_qt_appinfo(client);
		return;
	}
	// session: the name of the session eMotion has open (also sent as "session <name>" on a change)
	if (strcmp(line, "session") == 0) {
		cs_qt_session(client);
		return;
	}
	if (strcmp(line, "page") == 0) {
		cs_qt_page(client);
		return;
	}
	// modepreset: the current Modes preset of each mixer view ("sig modePreset [view,id]", also sent on a
	// change). modepreset <view 0|1> <1-8>: recall one, as a click in that view's Modes panel.
	// modenames: the session's preset names ("modename <id> <name>" lines, then "modenames <n>").
	if (strcmp(line, "modepreset") == 0) {
		for (int v = 0; v < 2; v++)
			if (g_modePreset[v] > 0)
				net_reply(client, "sig modePreset [%d,%d]", v, g_modePreset[v]);
		net_reply(client, "ok modepreset");
		return;
	}
	// mixlayer: the INPUT / MIX layers of each mixer ("sig mixLayer [view,active,mix]", also sent on a change).
	// mixlayer <view 0|1> <0 INPUTS | 1 MIX>: press that button of the mixer's Modes panel (80-channel mode).
	if (strcmp(line, "mixlayer") == 0) {
		for (int v = 0; v < 2; v++)
			if (g_mixLayer[v] >= 0)
				net_reply(client, "sig mixLayer [%d,%s,%s]", v, (g_mixLayer[v] & 2) ? "true" : "false", (g_mixLayer[v] & 1) ? "true" : "false");
		net_reply(client, "ok mixlayer");
		return;
	}
	if (strncmp(line, "modepreset ", 11) == 0 || strcmp(line, "modenames") == 0 || strncmp(line, "mixlayer ", 9) == 0) {
#ifdef _WIN32
		int view = -1, preset = 0;
		const int names = strcmp(line, "modenames") == 0, layer = strncmp(line, "mixlayer ", 9) == 0;
		if (layer ? (sscanf_s(line + 9, "%d %d", &view, &preset) != 2 || (view != 0 && view != 1) || preset < 0 || preset > 1)
			  : !names && (sscanf_s(line + 11, "%d %d", &view, &preset) != 2 || (view != 0 && view != 1) || preset < 1 || preset > 8)) {
			net_reply(client, "err syntax %s", line);
			return;
		}
		if (g_mm.state != 2) {
			mm_scan_start();
			net_reply(client, "err busy %s (looking for eMotion's mixer views: %s)", line, g_mm.why[0] ? g_mm.why : "searching");
			return;
		}
		cs_qt_modes(names ? 1 : layer ? 3 : 2, view, preset, client);
#else
		int view = -1, preset = 0;
		const int names = strcmp(line, "modenames") == 0, layer = strncmp(line, "mixlayer ", 9) == 0;
		if (layer ? (sscanf_s(line + 9, "%d %d", &view, &preset) != 2 || (view != 0 && view != 1) || preset < 0 || preset > 1)
			  : !names && (sscanf_s(line + 11, "%d %d", &view, &preset) != 2 || (view != 0 && view != 1) || preset < 1 || preset > 8)) {
			net_reply(client, "err syntax %s", line);
			return;
		}
		cs_qt_modes(names ? 1 : layer ? 3 : 2, view, preset, client); // macOS: companion_surface_macmodes.cpp, on the GUI thread
#endif
		return;
	}
	// modes scan | info | load <mapper> <preset> | dump <mapper> <offset> <length>  (research)
	if (strncmp(line, "modes ", 6) == 0) {
#ifdef _WIN32
		int a = -1, b = -1, c = 0;
		if (strcmp(line + 6, "scan") == 0) {
			mm_scan_start();
			net_reply(client, "ok modes scan started");
		} else if (strcmp(line + 6, "info") == 0) {
			net_reply(client, "modes state %d (%s) slot %d dispatch %p vftables %d mappers %d scan %llu ms layout %s", g_mm.state,
				  g_mm.why, g_mm.slot, g_mm.dispatch, g_mm.nVtables, g_mm.count, (unsigned long long)g_mm.scanMs,
				  g_mmPicked ? g_mmL->name : "none");
			for (int k = 0; k < g_mm.nVtables; k++)
				net_reply(client, "modes vftable %d %p slot -> %p", k, (void *)g_mm.vtables[k], g_mm.vtables[k][g_mm.slot]);
			for (int i = 0; i < g_mm.count; i++)
				net_reply(client, "modes mapper %d %p vftable %p view %d valid %d", i, (void *)g_mm.inst[i], *(void **)g_mm.inst[i],
					  g_mm.view[i], mm_valid(g_mm.inst[i]));
		} else if (sscanf_s(line + 6, "load %d %d", &a, &b) == 2) {
			cs_qt_modes(0, a, b, client);
		} else if (strncmp(line + 6, "event ", 6) == 0) {
			int ctl = -1, type = 5;
			double value = 1;
			if (sscanf_s(line + 12, "%d %d %d %lf", &a, &ctl, &type, &value) == 4)
				cs_qt_modes_event(a, ctl, type, value, client);
			else
				net_reply(client, "err syntax %s", line);
		} else if (sscanf_s(line + 6, "dump %d %x %x", &a, &b, &c) == 3 && a >= 0 && a < g_mm.count && b >= 0 && c > 0 && c <= 0x10000) {
			const uint8_t *o = g_mm.inst[a];
			for (int off = b; off < b + c; off += 64) {
				char hex[64 * 2 + 1];
				int k = 0;
				for (; k < 64 && off + k < b + c; k++) {
					if (!readable(o + off + k, 1))
						break;
					snprintf(hex + k * 2, 3, "%02x", o[off + k]);
				}
				hex[k * 2] = 0;
				net_reply(client, "modes dump %d %x %s", a, off, hex);
			}
		} else {
			net_reply(client, "err syntax %s", line);
		}
#else
		net_reply(client, "err unsupported %s", line);
#endif
		return;
	}
	// imsend <dst> <message> <hex from +0x14>: an InterMapper command from our surface (research).
	if (strncmp(line, "imsend ", 7) == 0) {
		int dst = -1, msg = 0;
		char hex[1024] = "";
		if (sscanf_s(line + 7, "%d %d %1023s", &dst, &msg, hex CS_SZ(sizeof hex)) < 2) {
			net_reply(client, "err syntax %s", line);
			return;
		}
		if (!host_ok(6) || !resolve_memobj()) {
			net_reply(client, "err no-host %s", line);
			return;
		}
		static uint8_t cmd[0x400];
		memset(cmd, 0, sizeof cmd);
		size_t size = 0x9d, n = strlen(hex) / 2;
		if (0x14 + n > size)
			size = 0x14 + n;
		if (size > sizeof cmd) {
			net_reply(client, "err too-long %s", line);
			return;
		}
		for (size_t i = 0; i < n; i++) {
			unsigned b = 0;
			sscanf_s(hex + 2 * i, "%2x", &b);
			cmd[0x14 + i] = (uint8_t)b;
		}
		*(uint32_t *)(cmd + 0x00) = (uint32_t)size;
		*(int32_t *)(cmd + 0x04) = msg;
		*(int32_t *)(cmd + 0x08) = CS_SURFACE;
		*(int32_t *)(cmd + 0x0c) = dst;
		int arc = 0;
		const intptr_t rc = send_intermap(cmd, size, &arc);
		probe_log("IMSEND msg=%d dst=%d size=0x%zx -> assign=%d rc=%lld", msg, dst, size, arc, (long long)rc);
		net_reply(client, "ok imsend %d %d rc=%lld", msg, dst, (long long)rc);
		return;
	}
	// ukreg <slot> <action> <selection> <trackType> <trackIndex>: register a shortcut on our
	// surface; ukdown / ukup <slot>: press / release it like a surface key (eMotion's GUI runs it).
	if (strncmp(line, "ukreg ", 6) == 0) {
		int slot = 0, action = 0, sel = -1, keyTt = -1, keyTi = -1;
		if (sscanf_s(line + 6, "%d %d %d %d %d", &slot, &action, &sel, &keyTt, &keyTi) < 2) {
			net_reply(client, "err syntax %s", line);
			return;
		}
		char fn[96];
		sprintf_s(fn, sizeof fn, "fn %d %d %d %d %d %d", action, sel, keyTt, keyTi, slot, CS_SURFACE);
		run_user_key_function(fn, client);
		return;
	}
	if (strncmp(line, "ukdown ", 7) == 0 || strncmp(line, "ukup ", 5) == 0) {
		int down = line[2] == 'd';
		cs_qt_userkey(CS_SURFACE, atoi(line + (down ? 7 : 5)), down, client);
		return;
	}
	// raw <api 0-6> <size> [<offset>=<type>:<value> ...]: build any host struct (zeroed, size at +0)
	// and call host api[n] with it; types u8 u16 i32 u32 f64 str. For research: lets new
	// requests be tried without rebuilding the driver. Reply: raw <rc> <hex of the struct>
	if (strncmp(line, "raw ", 4) == 0) {
		int api = -1, size = 0, used = 0;
		if (sscanf_s(line + 4, "%d %i%n", &api, &size, &used) < 2 || api < 0 || api > 6 || size < 8 || size > 0x4000) {
			net_reply(client, "err syntax %s", line);
			return;
		}
		if (!host_ok(api)) {
			net_reply(client, "err no-host %s", line);
			return;
		}
		static uint8_t rb[0x4000 + 0x40];
		memset(rb, 0, sizeof rb);
		*(uint32_t *)rb = (uint32_t)size;
		const char *q = line + 4 + used;
		char spec[200];
		int consumed = 0;
		while (sscanf_s(q, " %199s%n", spec CS_SZ(sizeof spec), &consumed) == 1) {
			q += consumed;
			unsigned off = 0;
			char type[8] = {0};
			int at = 0;
			if (sscanf_s(spec, "%i=%7[a-z0-9]:%n", &off, type CS_SZ(sizeof type), &at) < 2 || !at || off >= (unsigned)size) {
				net_reply(client, "err spec %s", spec);
				return;
			}
			const char *v = spec + at;
			if (strcmp(type, "u8") == 0)
				rb[off] = (uint8_t)strtoul(v, NULL, 0);
			else if (strcmp(type, "u16") == 0)
				*(uint16_t *)(rb + off) = (uint16_t)strtoul(v, NULL, 0);
			else if (strcmp(type, "i32") == 0)
				*(int32_t *)(rb + off) = (int32_t)strtol(v, NULL, 0);
			else if (strcmp(type, "u32") == 0)
				*(uint32_t *)(rb + off) = (uint32_t)strtoul(v, NULL, 0);
			else if (strcmp(type, "f64") == 0)
				*(double *)(rb + off) = strtod(v, NULL);
			else if (strcmp(type, "str") == 0)
				strncpy_s((char *)rb + off, (size_t)size - off, v, _TRUNCATE);
			else {
				net_reply(client, "err type %s", spec);
				return;
			}
		}
		intptr_t rc = ((host_fn)g_api[api])(g_core, rb);
		int shown = size < 0x700 ? size : 0x700;
		static char hex[0x700 * 2 + 1];
		for (int i = 0; i < shown; i++)
			snprintf(hex + i * 2, 3, "%02x", rb[i]);
		hex[shown * 2] = 0;
		net_reply(client, "raw %lld %s", (long long)rc, hex);
		return;
	}
	// meters <tt> <track> <mask hex>: register (mask 0 = remove) a strip's meters with eMotion's
	// meter engine; bit k = meter k (16-31 = output legs). Values arrive with `sub meters 1`.
	if (strncmp(line, "meters ", 7) == 0) {
		int mTt = 0, mTr = 0;
		unsigned long long mask = 0;
		if (sscanf_s(line + 7, "%d %d %llx", &mTt, &mTr, &mask) < 3) {
			net_reply(client, "err syntax %s", line);
			return;
		}
		if (!host_ok(0)) {
			net_reply(client, "err no-host %s", line);
			return;
		}
		intptr_t rc = meters_register(mTt, mTr, mask);
		net_reply(client, "ok meters %d %d %llx rc=%lld", mTt, mTr, mask, (long long)rc);
		return;
	}
	// props <tt> <track> <group> <secType> <secIdx> <cid>: control properties, the 0x2fd-byte
	// WSMixerControl that MyRemote's GetCtrlProps_* and the MiDiPLUS plugin page tables use
	// (+0x20 = 4, +0x28 = 4). Reply: props <address> <rc> <min> <max> <step> <value> | <texts found> | <hex 0x1d0..>
	if (strncmp(line, "props ", 6) == 0) {
		int pTt = 0, pTr = 0, pG = 0, pST = -1, pSI = -1, pCid = 0;
		if (sscanf_s(line + 6, "%d %d %d %d %d %d", &pTt, &pTr, &pG, &pST, &pSI, &pCid) < 6) {
			net_reply(client, "err syntax %s", line);
			return;
		}
		if (!host_ok(1)) {
			net_reply(client, "err no-host %s", line);
			return;
		}
		static uint8_t pc[0x2fd + 0x40];
		memset(pc, 0, sizeof pc);
		*(uint32_t *)(pc + 0x00) = 0x2fd;
		*(uint32_t *)(pc + 0x20) = 4;
		*(uint32_t *)(pc + 0x24) = 0x20;
		*(uint32_t *)(pc + 0x28) = 4;
		*(int32_t *)(pc + 0x2c) = pTt;
		*(int32_t *)(pc + 0x30) = pTr;
		*(int32_t *)(pc + 0x34) = pG;
		*(int32_t *)(pc + 0x38) = send_sec_in(pG, pST);
		*(int32_t *)(pc + 0x3c) = pSI;
		*(int32_t *)(pc + 0x40) = pCid;
		intptr_t rc = ((host_fn)g_api[1])(g_core, pc);
		char texts[600] = {0};
		size_t tl = 0;
		for (size_t i = 0x50; i < 0x2fd && tl + 100 < sizeof texts;) {
			size_t n = 0;
			while (i + n < 0x2fd && pc[i + n] >= 32 && pc[i + n] < 127)
				n++;
			if (n >= 2) {
				tl += (size_t)snprintf(texts + tl, sizeof texts - tl, "@%zx='%.*s' ", i, (int)(n > 60 ? 60 : n), (const char *)pc + i);
				i += n;
			} else {
				i++;
			}
		}
		// The raw tail is only for research (verbose log on); normal replies stay small.
		char hex[(0x2fd - 0x1d0) * 2 + 1] = {0};
		if (g_debug)
			for (size_t i = 0x1d0; i < 0x2fd; i++)
				snprintf(hex + (i - 0x1d0) * 2, 3, "%02x", pc[i]);
		net_reply(client, "props %d %d %d %d %d %d %lld %.9g %.9g %.9g %.9g | %s| %s", pTt, pTr, pG, pST, pSI, pCid, (long long)rc,
			  *(double *)(pc + 0x1d8), *(double *)(pc + 0x1e0), *(double *)(pc + 0x1e8), *(double *)(pc + 0x48), texts, hex);
		return;
	}
	// getu / setu <mode> <tt> <track> <group> <secType> <secIdx> <cid> [value]: like getx / setx
	// with the WSMixerControl mode field (+0x44) set: 0 raw, 1 relative change, 3 real-world
	// units (dB, Hz…), others as eMotion defines them. Reply: valu <mode> <address> <rc> <value> <text>
	if (strncmp(line, "getu ", 5) == 0 || strncmp(line, "setu ", 5) == 0) {
		int isSetU = line[0] == 's', mode = 0, uTt = 0, uTr = 0, uG = 0, uST = -1, uSI = -1, uCid = 0;
		double uVal = 0;
		int got = sscanf_s(line + 5, "%d %d %d %d %d %d %d %lf", &mode, &uTt, &uTr, &uG, &uST, &uSI, &uCid, &uVal);
		if (got < 7 + isSetU) {
			net_reply(client, "err syntax %s", line);
			return;
		}
		if (!host_ok(isSetU ? 0 : 1)) {
			net_reply(client, "err no-host %s", line);
			return;
		}
		static uint8_t uc[CTL_SIZE + 64];
		memset(uc, 0, sizeof uc);
		*(uint32_t *)(uc + 0x00) = CTL_SIZE;
		*(uint32_t *)(uc + 0x24) = 0x20;
		*(int32_t *)(uc + 0x2c) = uTt;
		*(int32_t *)(uc + 0x30) = uTr;
		*(int32_t *)(uc + 0x34) = uG;
		*(int32_t *)(uc + 0x38) = send_sec_in(uG, uST);
		*(int32_t *)(uc + 0x3c) = uSI;
		*(int32_t *)(uc + 0x40) = uCid;
		*(int32_t *)(uc + 0x44) = mode;
		*(double *)(uc + 0x48) = isSetU ? uVal : -12345;
		intptr_t rc = ((host_fn)g_api[isSetU ? 0 : 1])(g_core, uc);
		char txt[0x81];
		ctl_text(uc, txt, sizeof txt);
		net_reply(client, "valu %d %d %d %d %d %d %d %lld %.9g %s", mode, uTt, uTr, uG, uST, uSI, uCid, (long long)rc, *(double *)(uc + 0x48), txt);
		return;
	}
	if (strncmp(line, "qt ", 3) == 0) {
		cs_qt_command(line + 3, client); // answered later from eMotion's GUI thread
		return;
	}
	if (strncmp(line, "uk ", 3) == 0 || strncmp(line, "fn ", 3) == 0) {
		run_user_key_function(line, client);
		return;
	}
	if (sscanf_s(line, "dump %d %d", &grp, &cid) == 2) {
		static uint8_t t[CTL_SIZE];
		if (find_template(grp, cid, t)) {
			char l[48];
			sprintf_s(l, sizeof l, "template g%d c%d", grp, cid);
			dump(l, t, CTL_SIZE);
		} else {
			probe_log("CMD dump g%d c%d: no template", grp, cid);
		}
		return;
	}
	char op[8] = {0};
	if (sscanf_s(line, "%7s", op CS_SZ(sizeof op)) != 1) {
		net_reply(client, "err syntax %s", line);
		return;
	}
	int full = strcmp(op, "setx") == 0 || strcmp(op, "getx") == 0;
	int isSet = strcmp(op, "set") == 0 || strcmp(op, "setx") == 0 || strcmp(op, "setz") == 0 || strcmp(op, "setf") == 0;
	int isGet = strcmp(op, "get") == 0 || strcmp(op, "getx") == 0 || strcmp(op, "getz") == 0;
	if (!isSet && !isGet) {
		net_reply(client, "err unknown-command %s", line);
		return;
	}
	const char *args = line + strlen(op);
	int got, base;
	if (full) {
		base = 6;
		got = sscanf_s(args, "%d %d %d %d %d %d %lf %x", &tt, &tr, &grp, &sT, &sI, &cid, &val, &flags);
	} else {
		base = 4;
		got = sscanf_s(args, "%d %d %d %d %lf %x", &tt, &tr, &grp, &cid, &val, &flags);
	}
	if (got < base + (isSet ? 1 : 0)) {
		net_reply(client, "err syntax %s", line);
		return;
	}
	if (!host_ok(isSet ? 0 : 1)) {
		probe_log("CMD %s refused: no host context (core=%p)", op, g_core);
		net_reply(client, "err no-host %s", line);
		return;
	}
	static uint8_t ctl[CTL_SIZE + 64];
	memset(ctl, 0, sizeof ctl);
	*(uint32_t *)(ctl + 0x00) = CTL_SIZE;
	*(uint32_t *)(ctl + 0x08) = got >= base + 2 ? flags : 0; // 0 = as in user-originated changes
	*(uint32_t *)(ctl + 0x24) = 0x20;
	*(int32_t *)(ctl + 0x2c) = tt;
	*(int32_t *)(ctl + 0x30) = tr;
	*(int32_t *)(ctl + 0x34) = grp;
	*(int32_t *)(ctl + 0x38) = send_sec_in(grp, sT); // replies keep the client's numbering
	*(int32_t *)(ctl + 0x3c) = sI;
	*(int32_t *)(ctl + 0x40) = cid;
	if (isSet) {
		*(double *)(ctl + 0x48) = val;
		intptr_t rc = ((host_fn)g_api[0])(g_core, ctl);
		probe_log("CMD set tt=%d track=%d group=%d sT=%d sI=%d cid=%d val=%g -> rc=%lld", tt, tr, grp, sT, sI, cid, val, (long long)rc);
		if (rc != 0)
			net_reply(client, "err set rc=%lld %s", (long long)rc, line);
	} else {
		*(double *)(ctl + 0x48) = -12345;
		intptr_t rc = ((host_fn)g_api[1])(g_core, ctl);
		char txt[0x81];
		ctl_text(ctl, txt, sizeof txt);
		probe_log("CMD get tt=%d track=%d group=%d sT=%d sI=%d cid=%d -> rc=%lld val=%g text='%s'", tt, tr, grp, sT, sI, cid, (long long)rc,
			  *(double *)(ctl + 0x48), txt);
		net_reply(client, "val %d %d %d %d %d %d %lld %.9g %s", tt, tr, grp, sT, sI, cid, (long long)rc, *(double *)(ctl + 0x48), txt);
	}
}

// Command file (debug path, same commands, no replies).
static void run_commands(void)
{
	FILE *f = NULL;
	if (fopen_s(&f, CMD_PATH, "r") != 0 || !f)
		return;
	char line[256];
	char cmds[16][256];
	int nc = 0;
	while (nc < 16 && fgets(line, sizeof line, f))
		strcpy_s(cmds[nc++], sizeof cmds[0], line);
	fclose(f);
	DeleteFileA(CMD_PATH);
	for (int i = 0; i < nc; i++) {
		cmds[i][strcspn(cmds[i], "\r\n")] = 0;
		if (cmds[i][0])
			exec_line(cmds[i], 0);
	}
}

// ── IP control server ────────────────────────────────────────────────────────────
// TCP, one text line per command (see exec_line). Commands are queued by the network
// thread and run on eMotion's driver thread (MixerParamWasChanged heartbeat, ~23 Hz),
// the only thread the host API is known to be safe on. Replies and the control
// feedback stream go back on the same socket:
//   on connect   hello lv1ctl 1 <authRequired 0|1> <driverVersion>
//   auth <pw>    -> ok auth | err auth          (only when a password is configured)
//   ping         -> pong                        (answered by the network thread)
//   sub 0|1      -> ok sub <n>                  (control feedback on/off, default on)
//   sub session 0|1 -> ok sub session <n>       ("session <name>" on every session change, also with sub 0)
//   session      -> session <name>              (the session eMotion has open; VSTHost follows LV1 sessions by it)
//   feedback     ctl <tt> <track> <group> <secType> <secIdx> <cid> <value> <flags> <text>
// Config: <this dll>.ini   [net] port=9460  bind=0.0.0.0  password=   [log] debug=1
#define NET_DEFAULT_PORT 9460
#define NET_MAX_CLIENTS 8
#define NET_LINE_MAX 512
#define NET_OUT_MAX (256 * 1024)
#define NET_Q_MAX 1024
#define NET_DRAIN_PER_TICK 64

typedef struct {
	SOCKET s;
	unsigned id; // (generation << 8) | slot; replies to a stale id are dropped
	int sub;
	int subIm;  // InterMapper messages: 0 off, 1 header + first bytes, 2 whole payload
	int subPar; // mixer parameter changes
	int subMeters; // meter values (mtr lines)
	int subSess;   // "session <name>" lines (VSTHost units follow LV1 sessions by name)
	int authed;
	int overflow;
	int inLen;
	size_t outLen;
	char ip[64];
	char in[NET_LINE_MAX];
	char out[NET_OUT_MAX];
} net_client_t;

static net_client_t g_cl[NET_MAX_CLIENTS];
static CRITICAL_SECTION g_netLock; // g_cl[].out/outLen/id/sub, the queue; sockets change only on the net thread
#ifdef _WIN32
static HANDLE g_netThread;
#else
static pthread_t g_netThread;
static int g_netRunning;
#endif
static volatile LONG g_netStop;
static unsigned g_netGen;
static int g_netPort = NET_DEFAULT_PORT;
static char g_netBind[64] = "0.0.0.0";
static char g_netPassword[64];
static volatile LONG g_netListening;
static volatile LONG g_statusDirty = 1; // tile status needs re-sending (client count changed)
static char g_iniPath[MAX_PATH];

static struct {
	unsigned client;
	char line[NET_LINE_MAX];
} g_q[NET_Q_MAX];
static int g_qHead, g_qTail;

// ── Modifier keys held for Companion (key ctrl|alt|shift 1|0) ──
// Real key presses injected into the system, so eMotion and our own shortcuts (Ctrl+Alt + drag =
// rotate, the knob views) see them exactly like the keyboard: eMotion's user-key Alt / Ctrl
// functions cannot be held together. A key goes up again when the client that pressed it
// disconnects or the server stops. Under g_netLock.
static unsigned g_keyOwner[KEY_COUNT]; // client id holding the key down, 0 = up

static void key_inject(int k, int down)
{
#ifdef _WIN32
	INPUT in[3];
	UINT n = 0;
	memset(in, 0, sizeof in);
	if (!down && g_keys[k].vk == VK_LMENU) { // Alt pressed and released alone would open the window menu: mask it
		in[n].type = INPUT_KEYBOARD;
		in[n++].ki.wVk = 0xE8;
		in[n].type = INPUT_KEYBOARD;
		in[n].ki.wVk = 0xE8;
		in[n++].ki.dwFlags = KEYEVENTF_KEYUP;
	}
	in[n].type = INPUT_KEYBOARD;
	in[n].ki.wVk = g_keys[k].vk;
	in[n].ki.wScan = (WORD)MapVirtualKeyA(g_keys[k].vk, MAPVK_VK_TO_VSC);
	in[n++].ki.dwFlags = down ? 0 : KEYEVENTF_KEYUP;
	const UINT sent = SendInput(n, in, sizeof in[0]);
	probe_log("KEY %s %s (%u of %u events)", g_keys[k].name, down ? "down" : "up", sent, n);
#else
	(void)k;
	(void)down;
#endif
}

static int keys_set(int k, int down, unsigned client)
{
#ifndef _WIN32
	(void)k;
	(void)down;
	(void)client;
	return 0;
#else
	EnterCriticalSection(&g_netLock);
	if (down && !g_keyOwner[k])
		key_inject(k, 1);
	else if (!down && g_keyOwner[k])
		key_inject(k, 0);
	g_keyOwner[k] = down ? (client ? client : 1) : 0;
	LeaveCriticalSection(&g_netLock);
	return 1;
#endif
}

static void keys_release_owner_locked(unsigned client)
{
	for (int k = 0; k < KEY_COUNT; k++)
		if (g_keyOwner[k] == client) {
			key_inject(k, 0);
			g_keyOwner[k] = 0;
		}
}

static void net_init(void)
{
	InitializeCriticalSection(&g_netLock);
	for (int i = 0; i < NET_MAX_CLIENTS; i++)
		g_cl[i].s = INVALID_SOCKET;
}

static void net_append_locked(net_client_t *c, const char *s, size_t n)
{
	if (c->s == INVALID_SOCKET)
		return;
	if (c->outLen + n > sizeof c->out) {
		c->overflow = 1; // slow reader: drop rather than block eMotion
		return;
	}
	memcpy(c->out + c->outLen, s, n);
	c->outLen += n;
}

static int net_format(char *buf, int cap, const char *fmt, va_list ap)
{
	int n = vsnprintf(buf, (size_t)cap - 1, fmt, ap);
	if (n < 0)
		return 0;
	if (n > cap - 2)
		n = cap - 2;
	buf[n++] = '\n';
	return n;
}

static void net_reply(unsigned client, const char *fmt, ...)
{
	if (!client)
		return;
	char buf[4096];
	va_list ap;
	va_start(ap, fmt);
	int n = net_format(buf, sizeof buf, fmt, ap);
	va_end(ap);
	EnterCriticalSection(&g_netLock);
	net_client_t *c = &g_cl[(client & 0xff) % NET_MAX_CLIENTS];
	if (c->id == client)
		net_append_locked(c, buf, (size_t)n);
	LeaveCriticalSection(&g_netLock);
}

static void net_broadcast(const char *fmt, ...)
{
	char buf[1024];
	va_list ap;
	va_start(ap, fmt);
	int n = net_format(buf, sizeof buf, fmt, ap);
	va_end(ap);
	EnterCriticalSection(&g_netLock);
	for (int i = 0; i < NET_MAX_CLIENTS; i++)
		if (g_cl[i].sub && g_cl[i].authed)
			net_append_locked(&g_cl[i], buf, (size_t)n);
	LeaveCriticalSection(&g_netLock);
}

// Raw eMotion traffic for clients that asked for it (sub im / sub par).
static void net_broadcast_level(int which, int level, const char *line, size_t n)
{
	EnterCriticalSection(&g_netLock);
	for (int i = 0; i < NET_MAX_CLIENTS; i++) {
		net_client_t *c = &g_cl[i];
		int want = which == 0 ? c->subIm : which == 1 ? c->subPar : c->subMeters;
		if (c->authed && want >= level)
			net_append_locked(c, line, n);
	}
	LeaveCriticalSection(&g_netLock);
}

static void net_close_locked(net_client_t *c)
{
	if (c->id)
		keys_release_owner_locked(c->id);
	if (c->s != INVALID_SOCKET)
		closesocket(c->s);
	c->s = INVALID_SOCKET;
	c->id = 0;
	c->outLen = 0;
	c->inLen = 0;
	c->sub = 0;
}

// ── Status on our tile in eMotion's Controls panel: "ON" (green) with Companion connected ──
// WSMixerParam 0x1b77 (SurfaceStatus), built like MyRemote's server does it
// (WCRx_ExternalService::NotifyConnectedClientCountOnSDThread) and set through host api[4].
// Its strings are WCFixedString {begin, capacity, end, buffer} pointing into the struct.
static void fixed_str(uint8_t *p, size_t at, size_t cap, size_t bufAt, const char *text)
{
	char *buf = (char *)(p + bufAt);
	size_t n = strlen(text);
	if (n > cap)
		n = cap;
	memcpy(buf, text, n);
	buf[n] = 0;
	*(char **)(p + at) = buf;
	*(uint64_t *)(p + at + 8) = cap;
	*(char **)(p + at + 16) = buf + n;
}

static int net_client_count(void)
{
	int n = 0;
	EnterCriticalSection(&g_netLock);
	for (int i = 0; i < NET_MAX_CLIENTS; i++)
		if (g_cl[i].s != INVALID_SOCKET && g_cl[i].authed)
			n++;
	LeaveCriticalSection(&g_netLock);
	return n;
}

static void send_status(void)
{
	if (!host_ok(4))
		return;
	int clients = net_client_count();
	static uint8_t p[0xa00];
	memset(p, 0, sizeof p);
	*(uint64_t *)(p + 0x04) = 2; // struct type 2 = mixer param
	*(uint32_t *)(p + 0x28) = 0x1b77;
	*(int32_t *)(p + 0x2c) = -1;
	p[0x34] = 1;
	fixed_str(p, 0x35, 0x3ff, 0x4d, "Companion Surface");
	*(int32_t *)(p + 0x44d) = -1;
#ifdef _WIN32
	*(uint32_t *)(p + 0x451) = clients ? 0x00ff00 : 0xff0000;
	fixed_str(p, 0x455, 0xf, 0x46d, clients ? "ON" : "N/A");
	fixed_str(p, 0x47d, 0x3ff, 0x495, "");
#else
	// The colour is a long on the Mac (8 bytes): both strings after it sit 4 bytes further on
	// (WSMixerParamSurfaceStatus copy constructor in the Mac MixerCoreSG).
	*(uint64_t *)(p + 0x451) = clients ? 0x00ff00 : 0xff0000;
	fixed_str(p, 0x459, 0xf, 0x471, clients ? "ON" : "N/A");
	fixed_str(p, 0x481, 0x3ff, 0x499, "");
#endif
	intptr_t rc = ((host_fn)g_api[4])(g_core, p);
	probe_log("STATUS %s (%d client(s)) -> rc=%lld", clients ? "ON" : "N/A", clients, (long long)rc);
}

// Runs on eMotion's driver thread.
static void net_drain(void)
{
	if (InterlockedExchange(&g_statusDirty, 0))
		send_status();
	static char line[NET_LINE_MAX];
	for (int k = 0; k < NET_DRAIN_PER_TICK; k++) {
		unsigned client;
		EnterCriticalSection(&g_netLock);
		if (g_qHead == g_qTail) {
			LeaveCriticalSection(&g_netLock);
			return;
		}
		client = g_q[g_qHead].client;
		memcpy(line, g_q[g_qHead].line, sizeof line);
		g_qHead = (g_qHead + 1) % NET_Q_MAX;
		LeaveCriticalSection(&g_netLock);
		exec_line(line, client);
	}
}

// A complete line from a client (network thread).
static void net_line(net_client_t *c, const char *line)
{
	char buf[NET_LINE_MAX + 32];
	int n = 0;
	EnterCriticalSection(&g_netLock);
	if (!c->authed) {
		if (strncmp(line, "auth ", 5) == 0 && strcmp(line + 5, g_netPassword) == 0) {
			c->authed = 1;
			InterlockedExchange(&g_statusDirty, 1);
			n = sprintf_s(buf, sizeof buf, "ok auth\n");
		} else {
			n = sprintf_s(buf, sizeof buf, "err auth\n");
		}
	} else if (strcmp(line, "ping") == 0) {
		n = sprintf_s(buf, sizeof buf, "pong\n");
	} else if (strncmp(line, "sub im ", 7) == 0) {
		c->subIm = atoi(line + 7);
		n = sprintf_s(buf, sizeof buf, "ok sub im %d\n", c->subIm);
	} else if (strncmp(line, "sub meters ", 11) == 0) {
		c->subMeters = atoi(line + 11) != 0;
		n = sprintf_s(buf, sizeof buf, "ok sub meters %d\n", c->subMeters);
	} else if (strncmp(line, "sub session ", 12) == 0) {
		c->subSess = atoi(line + 12) != 0;
		n = sprintf_s(buf, sizeof buf, "ok sub session %d\n", c->subSess);
	} else if (strncmp(line, "sub par ", 8) == 0) {
		c->subPar = atoi(line + 8) != 0;
		n = sprintf_s(buf, sizeof buf, "ok sub par %d\n", c->subPar);
	} else if (strncmp(line, "sub ", 4) == 0) {
		c->sub = atoi(line + 4) != 0;
		n = sprintf_s(buf, sizeof buf, "ok sub %d\n", c->sub);
	} else if ((g_qTail + 1) % NET_Q_MAX == g_qHead) {
		n = sprintf_s(buf, sizeof buf, "err busy %s\n", line);
	} else {
		g_q[g_qTail].client = c->id;
		strcpy_s(g_q[g_qTail].line, NET_LINE_MAX, line);
		g_qTail = (g_qTail + 1) % NET_Q_MAX;
	}
	if (n > 0)
		net_append_locked(c, buf, (size_t)n);
	LeaveCriticalSection(&g_netLock);
}

static SOCKET net_listen(void)
{
	static int failures;
	SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (s == INVALID_SOCKET)
		return s;
	BOOL ex = TRUE;
	setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&ex, sizeof ex);
	struct sockaddr_in a;
	memset(&a, 0, sizeof a);
	a.sin_family = AF_INET;
	a.sin_port = htons((u_short)g_netPort);
	if (inet_pton(AF_INET, g_netBind, &a.sin_addr) != 1)
		a.sin_addr.s_addr = htonl(INADDR_ANY);
	if (bind(s, (struct sockaddr *)&a, sizeof a) != 0 || listen(s, 8) != 0) {
		if (failures++ % 30 == 0)
			probe_log("NET cannot listen on %s:%d (error %d), retrying", g_netBind, g_netPort, WSAGetLastError());
		closesocket(s);
		return INVALID_SOCKET;
	}
	u_long nb = 1;
	ioctlsocket(s, FIONBIO, &nb);
	failures = 0;
	probe_log("NET listening on %s:%d", g_netBind, g_netPort);
	return s;
}

static void net_accept(SOCKET ls)
{
	struct sockaddr_in a;
	socklen_t al = sizeof a;
	SOCKET s = accept(ls, (struct sockaddr *)&a, &al);
	if (s == INVALID_SOCKET)
		return;
#ifdef SO_NOSIGPIPE
	int nosig = 1; // a client gone while we write must not kill eMotion with SIGPIPE
	setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof nosig);
#endif
	u_long nb = 1;
	ioctlsocket(s, FIONBIO, &nb);
	BOOL nd = TRUE;
	setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&nd, sizeof nd);
	char ip[64] = "?";
	inet_ntop(AF_INET, &a.sin_addr, ip, sizeof ip);
	EnterCriticalSection(&g_netLock);
	int slot = 0;
	while (slot < NET_MAX_CLIENTS && g_cl[slot].s != INVALID_SOCKET)
		slot++;
	if (slot == NET_MAX_CLIENTS) {
		LeaveCriticalSection(&g_netLock);
		send(s, "err busy\n", 9, 0);
		closesocket(s);
		probe_log("NET refused %s: all %d slots in use", ip, NET_MAX_CLIENTS);
		return;
	}
	net_client_t *c = &g_cl[slot];
	c->s = s;
	c->id = (++g_netGen << 8) | (unsigned)slot;
	c->sub = 1;
	c->subIm = 0;
	c->subPar = 0;
	c->subMeters = 0;
	c->subSess = 0;
	c->authed = g_netPassword[0] == 0;
	c->overflow = 0;
	c->inLen = 0;
	c->outLen = 0;
	strcpy_s(c->ip, sizeof c->ip, ip);
	char hello[64];
	int n = sprintf_s(hello, sizeof hello, "hello lv1ctl 1 %d %s\n", !c->authed, CS_VERSION);
	net_append_locked(c, hello, (size_t)n);
	LeaveCriticalSection(&g_netLock);
	InterlockedExchange(&g_statusDirty, 1);
	probe_log("NET client %s connected (slot %d)", ip, slot);
}

static void net_read(net_client_t *c)
{
	char buf[4096];
	int n = recv(c->s, buf, sizeof buf, 0);
	if (n == 0 || (n < 0 && WSAGetLastError() != WSAEWOULDBLOCK)) {
		EnterCriticalSection(&g_netLock);
		net_close_locked(c);
		LeaveCriticalSection(&g_netLock);
		InterlockedExchange(&g_statusDirty, 1);
		probe_log("NET client slot %d disconnected", (int)(c - g_cl));
		return;
	}
	for (int k = 0; k < n; k++) {
		char ch = buf[k];
		if (ch == '\n' || ch == '\r') {
			if (c->inLen) {
				c->in[c->inLen] = 0;
				net_line(c, c->in);
				c->inLen = 0;
			}
		} else if (c->inLen < NET_LINE_MAX - 1) {
			c->in[c->inLen++] = ch; // longer lines are truncated
		}
	}
}

static void net_flush(void)
{
	EnterCriticalSection(&g_netLock);
	for (int i = 0; i < NET_MAX_CLIENTS; i++) {
		net_client_t *c = &g_cl[i];
		if (c->s == INVALID_SOCKET || !c->outLen)
			continue;
		int n = send(c->s, c->out, (int)c->outLen, 0);
		if (n > 0) {
			memmove(c->out, c->out + n, c->outLen - (size_t)n);
			c->outLen -= (size_t)n;
		} else if (n < 0 && WSAGetLastError() != WSAEWOULDBLOCK) {
			net_close_locked(c);
			InterlockedExchange(&g_statusDirty, 1);
			continue;
		}
		if (c->overflow && c->outLen < sizeof c->out / 2) {
			c->overflow = 0;
			net_append_locked(c, "warn overflow\n", 14);
		}
	}
	LeaveCriticalSection(&g_netLock);
}

#ifdef _WIN32
static DWORD WINAPI net_thread(LPVOID unused)
#else
static void *net_thread(void *unused)
#endif
{
	(void)unused;
	WSADATA wsa;
	if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
		probe_log("NET WSAStartup failed");
		return 0;
	}
	SOCKET ls = INVALID_SOCKET;
	int idle = 0;
	while (!g_netStop) {
		if (ls == INVALID_SOCKET) {
			ls = net_listen();
			if (ls == INVALID_SOCKET) {
				Sleep(2000);
				continue;
			}
			InterlockedExchange(&g_netListening, 1);
		}
		fd_set rd;
		FD_ZERO(&rd);
		FD_SET(ls, &rd);
		SOCKET top = ls; // POSIX select wants the highest descriptor + 1 (Windows ignores it)
		for (int i = 0; i < NET_MAX_CLIENTS; i++)
			if (g_cl[i].s != INVALID_SOCKET) {
				FD_SET(g_cl[i].s, &rd);
				if (g_cl[i].s > top)
					top = g_cl[i].s;
			}
		struct timeval tv = {0, 5000};
		int r = select((int)top + 1, &rd, NULL, NULL, &tv);
		if (r > 0) {
			if (FD_ISSET(ls, &rd))
				net_accept(ls);
			for (int i = 0; i < NET_MAX_CLIENTS; i++)
				if (g_cl[i].s != INVALID_SOCKET && FD_ISSET(g_cl[i].s, &rd))
					net_read(&g_cl[i]);
		} else if (r == SOCKET_ERROR && ++idle % 1000 == 0) {
			probe_log("NET select error %d", WSAGetLastError());
		}
		net_flush();
	}
	EnterCriticalSection(&g_netLock);
	for (int i = 0; i < NET_MAX_CLIENTS; i++)
		net_close_locked(&g_cl[i]);
	g_qHead = g_qTail = 0;
	LeaveCriticalSection(&g_netLock);
	if (ls != INVALID_SOCKET)
		closesocket(ls);
	InterlockedExchange(&g_netListening, 0);
	WSACleanup();
	probe_log("NET stopped");
	return 0;
}

// Settings live in %ProgramData%\Companion Surface\CompanionSurface.ini: eMotion cannot write
// next to the DLL (Program Files), and the settings window saves there. The installer
// creates that file; without it the defaults below apply.
static void net_config(void)
{
#ifdef _WIN32
	char dir[MAX_PATH] = {0};
	if (!GetEnvironmentVariableA("ProgramData", dir, sizeof dir))
		strcpy_s(dir, sizeof dir, "C:\\ProgramData");
	snprintf(g_iniPath, sizeof g_iniPath, "%s\\Companion Surface\\CompanionSurface.ini", dir);
#else
	CreateDirectoryA(CS_SHARED_DIR, NULL);
	snprintf(g_iniPath, sizeof g_iniPath, "%s/CompanionSurface.ini", CS_SHARED_DIR);
#endif
	g_netPort = (int)GetPrivateProfileIntA("net", "port", NET_DEFAULT_PORT, g_iniPath);
	GetPrivateProfileStringA("net", "bind", "0.0.0.0", g_netBind, sizeof g_netBind, g_iniPath);
	GetPrivateProfileStringA("net", "password", "", g_netPassword, sizeof g_netPassword, g_iniPath);
	g_debug = (int)GetPrivateProfileIntA("log", "debug", 0, g_iniPath);
	g_research = (int)GetPrivateProfileIntA("log", "research", 0, g_iniPath);
	probe_log("NET config %s: port=%d bind=%s password=%s debug=%d", g_iniPath, g_netPort, g_netBind,
		  g_netPassword[0] ? "set" : "none", g_debug);
}

static void net_start(void)
{
#ifdef _WIN32
	if (g_netThread)
		return;
	net_config();
	g_netStop = 0;
	g_netThread = CreateThread(NULL, 0, net_thread, NULL, 0, NULL);
#else
	if (g_netRunning)
		return;
	net_config();
	g_netStop = 0;
	g_netRunning = pthread_create(&g_netThread, NULL, net_thread, NULL) == 0;
#endif
}

static void net_stop(void)
{
#ifdef _WIN32
	if (!g_netThread)
		return;
	InterlockedExchange(&g_netStop, 1);
	WaitForSingleObject(g_netThread, 3000);
	CloseHandle(g_netThread);
	g_netThread = NULL;
#else
	if (!g_netRunning)
		return;
	InterlockedExchange(&g_netStop, 1);
	pthread_join(g_netThread, NULL);
	g_netRunning = 0;
#endif
}

// ── API for the Qt side ──────────────────────────────────────────────────────────
const char *cs_version(void)
{
	return CS_VERSION;
}
int cs_port(void)
{
	return g_netPort;
}
const char *cs_password(void)
{
	return g_netPassword;
}
int cs_debug(void)
{
	return g_debug;
}
int cs_listening(void)
{
	return g_netListening != 0;
}
const char *cs_ini_path(void)
{
	return g_iniPath;
}

// Connected clients' addresses, one per line. Returns how many.
int cs_clients(char *out, int cap)
{
	int n = 0;
	size_t used = 0;
	out[0] = 0;
	EnterCriticalSection(&g_netLock);
	for (int i = 0; i < NET_MAX_CLIENTS; i++) {
		if (g_cl[i].s == INVALID_SOCKET)
			continue;
		n++;
		int w = snprintf(out + used, (size_t)cap - used, "%s%s", used ? "\n" : "", g_cl[i].ip);
		if (w > 0 && used + (size_t)w < (size_t)cap)
			used += (size_t)w;
	}
	LeaveCriticalSection(&g_netLock);
	return n;
}

// Save the settings window and restart the server with them. Returns 0 when the file
// could not be written.
int cs_apply_config(int port, const char *password, int debug)
{
	char dir[MAX_PATH];
	strcpy_s(dir, sizeof dir, g_iniPath);
	char *slash = strrchr(dir, '\\');
	if (!slash)
		slash = strrchr(dir, '/');
	if (slash)
		*slash = 0;
	CreateDirectoryA(dir, NULL);
	char v[32];
	sprintf_s(v, sizeof v, "%d", port);
	int ok = WritePrivateProfileStringA("net", "port", v, g_iniPath) &&
		 WritePrivateProfileStringA("net", "password", password, g_iniPath) &&
		 WritePrivateProfileStringA("log", "debug", debug ? "1" : "0", g_iniPath);
	probe_log("settings saved to %s: port=%d password=%s debug=%d -> %s", g_iniPath, port, password[0] ? "set" : "none", debug,
		  ok ? "ok" : "FAILED");
	if (ok) {
		net_stop();
		net_start();
	}
	return ok;
}

// The settings file for the Qt side (UTF-8; Windows' Qt side uses the wide functions itself).
int cs_ini_get(const char *section, const char *key, const char *def, char *out, int cap)
{
	return (int)GetPrivateProfileStringA(section, key, def, out, (DWORD)cap, g_iniPath);
}

int cs_ini_set(const char *section, const char *key, const char *value)
{
	return WritePrivateProfileStringA(section, key, value, g_iniPath) != 0;
}

void cs_reply(unsigned client, const char *line)
{
	net_reply(client, "%s", line);
}

// "session <name>" for the clients that take the feedback stream or asked for session events (Qt side).
void cs_session_changed(const char *name)
{
	char buf[600];
	int n = sprintf_s(buf, sizeof buf, "session %s\n", name ? name : "");
	if (n <= 0)
		return;
	EnterCriticalSection(&g_netLock);
	for (int i = 0; i < NET_MAX_CLIENTS; i++)
		if (g_cl[i].authed && (g_cl[i].sub || g_cl[i].subSess))
			net_append_locked(&g_cl[i], buf, (size_t)n);
	LeaveCriticalSection(&g_netLock);
}

// A line for every client that receives the feedback stream (Qt side: eMotion signals).
void cs_broadcast(const char *line)
{
	net_broadcast("%s", line);
}

void cs_log(const char *msg)
{
	probe_log("%s", msg);
}

/** Clients re-read the routes they show when eMotion reports changed assignments (at most ~3 per second). */
static void assign_tick(void)
{
	static ULONGLONG last;
	if (!g_assignDirty)
		return;
	const ULONGLONG now = GetTickCount64();
	if (now - last < 300)
		return;
	last = now;
	InterlockedExchange(&g_assignDirty, 0);
	net_broadcast("sig assignmentsChanged []");
}

// WSMixerControl (layout from MixerController_MyMon_Control.dll CreateGEQMixerControl):
//   +0x00 u32 size (0x1d8)  +0x08 flags  +0x2c trackType  +0x30 track  +0x34 sectionGroup
//   +0x38 sectionType  +0x3c sectionIdx  +0x40 controlID  +0x48 double value
EXPORT intptr_t WMSD_ControllerDisplayUpdate(uintptr_t ctl, uintptr_t b, uintptr_t c, uintptr_t d)
{
	(void)ctl;
	(void)c;
	(void)d;
	static volatile LONG calls = 0;
	LONG n = InterlockedIncrement(&calls);
	const uint8_t *m = (const uint8_t *)b;
	if (!readable(m, 0x60))
		return 0;
	const uint32_t *u = (const uint32_t *)m;
	double v = *(const double *)(m + 0x48);
	if (u[0] == CTL_SIZE && readable(m, CTL_SIZE)) {
		rot_touch(m);
		rot_release(m);
		rot_guard(m);
		pan_from_ctl(m);
		char txt[0x81];
		ctl_text(m, txt, sizeof txt);
		patch_seen(m, v, txt);
		net_broadcast("ctl %d %d %d %d %d %d %.9g %x %s", (int)u[0x2c / 4], (int)u[0x30 / 4], (int)u[0x34 / 4],
			      send_sec_out((int)u[0x34 / 4], (int)u[0x38 / 4]), (int)u[0x3c / 4], (int)u[0x40 / 4], v, u[2], txt);
	}
	if (!g_debug || n > 3000)
		return 0;
	probe_log("CDU #%ld size=0x%x flags=0x%x trackType=%d track=%d group=%d secType=%d secIdx=%d cid=%d val=%.6g | +04=%d +0c=%d +10=%d +24=%d +28=%d +44=%d +50=%d",
		  n, u[0], u[2], (int)u[0x2c / 4], (int)u[0x30 / 4], (int)u[0x34 / 4], (int)u[0x38 / 4], (int)u[0x3c / 4],
		  (int)u[0x40 / 4], v, (int)u[1], (int)u[3], (int)u[4], (int)u[0x24 / 4], (int)u[0x28 / 4], (int)u[0x44 / 4],
		  (int)u[0x50 / 4]);
	if (n <= 6)
		dump("  full", m, 0x100);
	remember_template(m);
	return 0;
}

// Messages between surfaces (InterMapper events, flips, talk presets...): log every call
// on one line keyed by the first 0x30 bytes of arg2, and full deep dumps for the first
// 4 occurrences of each distinct key.
#define MAX_MSGKEYS 512
static uint32_t g_msgKey[MAX_MSGKEYS];
static LONG g_msgCnt[MAX_MSGKEYS];
static int g_nMsg;

static uint32_t fnv(const uint8_t *p, size_t n)
{
	uint32_t h = 2166136261u;
	for (size_t i = 0; i < n; i++)
		h = (h ^ p[i]) * 16777619u;
	return h;
}

static void log_message(const char *fn, uintptr_t ctl, uintptr_t b, uintptr_t c, uintptr_t d)
{
	(void)ctl;
	const uint8_t *m = (const uint8_t *)b;
	if (!readable(m, 0x40)) {
		probe_log("%s(b=%p c=%p d=%p)", fn, (void *)b, (void *)c, (void *)d);
		return;
	}
	// key: the integer header fields (skip pointer-looking qwords)
	uint8_t k[0x30];
	memcpy(k, m, sizeof k);
	uint32_t key = fnv(k, sizeof k) ^ fnv((const uint8_t *)fn, strlen(fn));
	EnterCriticalSection(&g_lock);
	int i = 0;
	while (i < g_nMsg && g_msgKey[i] != key)
		i++;
	if (i == g_nMsg && g_nMsg < MAX_MSGKEYS)
		g_msgKey[g_nMsg++] = key;
	LONG seen = i < MAX_MSGKEYS ? ++g_msgCnt[i] : 0;
	LeaveCriticalSection(&g_lock);
	const uint32_t *u = (const uint32_t *)m;
	if (seen <= 4 || seen % 200 == 0) {
		probe_log("%s key=%08x #%ld | %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x", fn, key, seen,
			  u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11]);
	}
	if (seen <= 4) {
		dump_deep("msg", m, 0x100);
		if (readable((void *)c, 0x40))
			dump_deep("arg3", (void *)c, 0x80);
	}
}

// InterMapper messages (type 4, id 0xfbf) carry a surface command in a WCStMemObj at
// +0x448 ({data, size, capacity}). Decode its header: size, WESurfaceMessage, m_eSurfaceDriversSrc.
#define MAX_IM 256
static uint64_t g_imKey[MAX_IM];
static LONG g_imCnt[MAX_IM];
static int g_nIm;

static void log_intermap(const uint8_t *m)
{
	if (!readable(m, 0x460) || *(const uint32_t *)(m + 4) != 4 || *(const uint32_t *)(m + 0x24) != 0xfbf)
		return;
	const uint8_t *data = *(const uint8_t *const *)(m + 0x448);
	size_t size = *(const size_t *)(m + 0x450);
	if (!data || size < 0x10 || size > 0x10000 || !readable(data, size < 0x140 ? size : 0x140))
		return;
	const uint32_t *u = (const uint32_t *)data;
	uint64_t key = ((uint64_t)u[1] << 32) | (uint32_t)u[2];
	EnterCriticalSection(&g_lock);
	int i = 0;
	while (i < g_nIm && g_imKey[i] != key)
		i++;
	if (i == g_nIm && g_nIm < MAX_IM)
		g_imKey[g_nIm++] = key;
	LONG seen = i < MAX_IM ? ++g_imCnt[i] : 0;
	LeaveCriticalSection(&g_lock);
	if (seen > 6 && seen % 100)
		return;
	char extra[160] = {0};
	if (u[1] == 0x25 && size >= 0xad)
		sprintf_s(extra, sizeof extra, " value=%g action=%d sel=%d tt=%d ti=%d", *(const double *)(data + 0x14),
			  *(const int32_t *)(data + 0x9d), *(const int32_t *)(data + 0xa1), *(const int32_t *)(data + 0xa5),
			  *(const int32_t *)(data + 0xa9));
	probe_log("IM msg=0x%x src=%d +0c=%d size=0x%zx (#%ld)%s", u[1], (int)u[2], (int)u[3], size, seen, extra);
	if (seen <= 3)
		dump("  im", data, size < 0x140 ? size : 0x140);
}

// im <msg> <src> <dst> <size> <value> <hex payload>  (level 1: first 0x40 bytes, level 2: all)
static void forward_intermap(const uint8_t *m)
{
	if (!readable(m, 0x460) || *(const uint32_t *)(m + 4) != 4 || *(const uint32_t *)(m + 0x24) != 0xfbf)
		return;
	int maxLevel = 0;
	EnterCriticalSection(&g_netLock);
	for (int i = 0; i < NET_MAX_CLIENTS; i++)
		if (g_cl[i].authed && g_cl[i].subIm > maxLevel)
			maxLevel = g_cl[i].subIm;
	LeaveCriticalSection(&g_netLock);
	if (!maxLevel)
		return;
	const uint8_t *data = *(const uint8_t *const *)(m + 0x448);
	size_t size = *(const size_t *)(m + 0x450);
	if (!data || size < 0x1c || size > 0x10000 || !readable(data, size))
		return;
	const uint32_t *u = (const uint32_t *)data;
	for (int level = 1; level <= maxLevel && level <= 2; level++) {
		size_t bytes = level == 1 ? (size < 0x40 ? size : 0x40) : size;
		size_t cap = 96 + bytes * 2;
		char *line = (char *)malloc(cap);
		if (!line)
			return;
		int n = snprintf(line, cap, "im %u %d %d %zu %.9g ", u[1], (int)u[2], (int)u[3], size, *(const double *)(data + 0x14));
		for (size_t i = 0; i < bytes && n > 0 && (size_t)n + 3 < cap; i++)
			n += snprintf(line + n, cap - (size_t)n, "%02x", data[i]);
		if (n > 0 && (size_t)n + 1 < cap) {
			line[n++] = '\n';
			net_broadcast_level(0, level, line, (size_t)n);
		}
		free(line);
	}
}

EXPORT intptr_t WMSD_MixerMessageSent(uintptr_t ctl, uintptr_t b, uintptr_t c, uintptr_t d)
{
	layout_from_message((const uint8_t *)b);
	forward_intermap((const uint8_t *)b);
	if (!g_debug)
		return 0;
	log_intermap((const uint8_t *)b);
	log_message("MixerMessageSent", ctl, b, c, d);
	return 0;
}
EXPORT intptr_t WMSD_MixerAssignmentsChanged(uintptr_t ctl, uintptr_t b, uintptr_t c, uintptr_t d)
{
	InterlockedExchange(&g_assignDirty, 1);
	InterlockedIncrement(&g_patchVer);
	if (!g_debug)
		return 0;
	log_message("MixerAssignmentsChanged", ctl, b, c, d);
	return 0;
}
EXPORT intptr_t WMSD_CommandStatusUpdate(uintptr_t ctl, uintptr_t b, uintptr_t c, uintptr_t d)
{
	if (!g_debug)
		return 0;
	log_message("CommandStatusUpdate", ctl, b, c, d);
	return 0;
}
