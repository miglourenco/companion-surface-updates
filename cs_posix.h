// macOS stand-ins for the few Win32 calls companion_surface.c uses, so the driver logic stays one
// source for both systems: locks, atomics, time, sockets, the CRT's _s functions and the
// GetPrivateProfile* ini functions (same file format as on Windows).
#pragma once

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <CoreGraphics/CoreGraphics.h>

typedef int32_t LONG;
typedef uint32_t DWORD;
typedef uint16_t WORD;
typedef uint64_t ULONGLONG;
typedef int BOOL;
typedef int SOCKET;
#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif
#define MAX_PATH 1024
#define INVALID_SOCKET (-1)
#define SOCKET_ERROR (-1)
#define WSAEWOULDBLOCK EWOULDBLOCK
#define WSAGetLastError() errno
#define closesocket close
// A listening server on POSIX wants SO_REUSEADDR (restart while old connections sit in TIME_WAIT);
// two servers on one port are still refused without SO_REUSEPORT.
#define SO_EXCLUSIVEADDRUSE SO_REUSEADDR

typedef struct {
	int unused;
} WSADATA;
#define MAKEWORD(a, b) 0
static inline int WSAStartup(int v, WSADATA *d)
{
	(void)v;
	(void)d;
	return 0;
}
static inline int WSACleanup(void)
{
	return 0;
}
static inline int ioctlsocket(SOCKET s, long cmd, u_long *arg) // FIONBIO only
{
	(void)cmd;
	const int fl = fcntl(s, F_GETFL, 0);
	return fcntl(s, F_SETFL, *arg ? fl | O_NONBLOCK : fl & ~O_NONBLOCK);
}

// ── Locks and atomics ──
typedef pthread_mutex_t CRITICAL_SECTION;
static inline void InitializeCriticalSection(CRITICAL_SECTION *m)
{
	pthread_mutexattr_t a;
	pthread_mutexattr_init(&a);
	pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE); // Win32 critical sections are re-entrant
	pthread_mutex_init(m, &a);
	pthread_mutexattr_destroy(&a);
}
#define EnterCriticalSection pthread_mutex_lock
#define LeaveCriticalSection pthread_mutex_unlock
typedef pthread_rwlock_t SRWLOCK;
#define SRWLOCK_INIT PTHREAD_RWLOCK_INITIALIZER
#define AcquireSRWLockExclusive pthread_rwlock_wrlock
#define AcquireSRWLockShared pthread_rwlock_rdlock
#define ReleaseSRWLockExclusive pthread_rwlock_unlock
#define ReleaseSRWLockShared pthread_rwlock_unlock
#define InterlockedExchange(p, v) __atomic_exchange_n((p), (v), __ATOMIC_SEQ_CST)
#define InterlockedIncrement(p) __atomic_add_fetch((p), 1, __ATOMIC_SEQ_CST)

// ── Time ──
static inline ULONGLONG GetTickCount64(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (ULONGLONG)t.tv_sec * 1000u + (ULONGLONG)t.tv_nsec / 1000000u;
}
#define Sleep(ms) usleep((useconds_t)(ms) * 1000u)

// ── CRT ──
#define sprintf_s snprintf
#define sscanf_s sscanf
#define _TRUNCATE ((size_t)-1)
static inline int strcpy_s(char *d, size_t n, const char *s)
{
	snprintf(d, n, "%s", s);
	return 0;
}
static inline int strncpy_s(char *d, size_t n, const char *s, size_t count)
{
	(void)count; // only ever called with _TRUNCATE
	snprintf(d, n, "%s", s);
	return 0;
}
static inline int fopen_s(FILE **f, const char *path, const char *mode)
{
	*f = fopen(path, mode);
	return *f ? 0 : errno;
}

// ── Files ──
#define DeleteFileA unlink
/** Like the installer's folder on Windows: every user may write there (eMotion runs as the user). */
static inline BOOL CreateDirectoryA(const char *dir, void *security)
{
	(void)security;
	if (mkdir(dir, 0777) != 0)
		return errno == EEXIST;
	chmod(dir, 0777);
	return TRUE;
}

// ── Keyboard and mouse (the rotate drag) ──
// eMotion's Ctrl shortcuts use Control on the Mac too (not Command); Alt is Option.
#define VK_LBUTTON 0x01
#define VK_SHIFT 0x10
#define VK_CONTROL 0x11
#define VK_MENU 0x12
typedef struct {
	LONG x, y;
} POINT;
static inline short GetAsyncKeyState(int vk)
{
	if (vk == VK_LBUTTON)
		return CGEventSourceButtonState(kCGEventSourceStateCombinedSessionState, kCGMouseButtonLeft) ? (short)0x8000 : 0;
	const CGEventFlags f = CGEventSourceFlagsState(kCGEventSourceStateCombinedSessionState);
	const CGEventFlags want = vk == VK_CONTROL ? kCGEventFlagMaskControl : vk == VK_MENU ? kCGEventFlagMaskAlternate : kCGEventFlagMaskShift;
	return (f & want) ? (short)0x8000 : 0;
}
static inline BOOL GetCursorPos(POINT *pt)
{
	CGEventRef e = CGEventCreate(NULL);
	if (!e)
		return FALSE;
	const CGPoint p = CGEventGetLocation(e);
	CFRelease(e);
	pt->x = (LONG)p.x;
	pt->y = (LONG)p.y;
	return TRUE;
}

// ── GetPrivateProfile* (ini files: [section], key=value, ; comments) ──
static char *cs_ini_load(const char *path, size_t *len)
{
	*len = 0;
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	fseek(f, 0, SEEK_END);
	const long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	char *buf = (char *)malloc(n > 0 ? (size_t)n + 1 : 1);
	if (!buf) {
		fclose(f);
		return NULL;
	}
	*len = n > 0 ? fread(buf, 1, (size_t)n, f) : 0;
	buf[*len] = 0;
	fclose(f);
	return buf;
}

/** Trimmed [b, e) of a line without its end of line. */
static void cs_ini_trim(const char **b, const char **e)
{
	while (*b < *e && isspace((unsigned char)**b))
		(*b)++;
	while (*e > *b && isspace((unsigned char)(*e)[-1]))
		(*e)--;
}

/** Find key in section: the value's [begin, end) and the line's [begin, end). Returns 1 when found.
 *  *secEnd = where that section's lines end (insertion point), NULL when the section is missing. */
static int cs_ini_find(const char *s, size_t len, const char *section, const char *key, const char **vb, const char **ve,
		       const char **lb, const char **le, const char **secEnd)
{
	int in = 0;
	*secEnd = NULL;
	const char *end = s + len;
	for (const char *p = s; p < end;) {
		const char *nl = memchr(p, '\n', (size_t)(end - p));
		const char *lineEnd = nl ? nl + 1 : end;
		const char *b = p, *e = nl ? nl : end;
		cs_ini_trim(&b, &e);
		if (b < e && *b == '[') {
			const char *nb = b + 1, *ne = memchr(nb, ']', (size_t)(e - nb));
			if (ne) {
				cs_ini_trim(&nb, &ne);
				in = (size_t)(ne - nb) == strlen(section) && strncasecmp(nb, section, (size_t)(ne - nb)) == 0;
				if (in)
					*secEnd = lineEnd;
			}
		} else if (in && b < e && *b != ';' && *b != '#') {
			const char *eq = memchr(b, '=', (size_t)(e - b));
			if (eq) {
				const char *kb = b, *ke = eq;
				cs_ini_trim(&kb, &ke);
				if ((size_t)(ke - kb) == strlen(key) && strncasecmp(kb, key, (size_t)(ke - kb)) == 0) {
					*vb = eq + 1;
					*ve = e;
					cs_ini_trim(vb, ve);
					*lb = p;
					*le = lineEnd;
					return 1;
				}
			}
			*secEnd = lineEnd;
		} else if (in && b < e) {
			*secEnd = lineEnd;
		}
		p = lineEnd;
	}
	return 0;
}

static DWORD GetPrivateProfileStringA(const char *section, const char *key, const char *def, char *out, DWORD cap, const char *path)
{
	size_t len;
	char *s = cs_ini_load(path, &len);
	const char *vb, *ve, *lb, *le, *se;
	if (s && cs_ini_find(s, len, section, key, &vb, &ve, &lb, &le, &se))
		snprintf(out, cap, "%.*s", (int)(ve - vb), vb);
	else
		snprintf(out, cap, "%s", def ? def : "");
	free(s);
	return (DWORD)strlen(out);
}

static unsigned GetPrivateProfileIntA(const char *section, const char *key, int def, const char *path)
{
	char v[64];
	GetPrivateProfileStringA(section, key, "", v, sizeof v, path);
	return v[0] ? (unsigned)strtol(v, NULL, 10) : (unsigned)def;
}

/** Replace or add key=value (a new section goes at the end), written to a temp file then renamed. */
static BOOL WritePrivateProfileStringA(const char *section, const char *key, const char *value, const char *path)
{
	size_t len;
	char *s = cs_ini_load(path, &len);
	const char *src = s ? s : "";
	const char *vb, *ve, *lb, *le, *se;
	char tmp[MAX_PATH + 8];
	snprintf(tmp, sizeof tmp, "%s.tmp", path);
	FILE *f = fopen(tmp, "wb");
	if (!f) {
		free(s);
		return FALSE;
	}
	if (cs_ini_find(src, len, section, key, &vb, &ve, &lb, &le, &se)) {
		fwrite(src, 1, (size_t)(lb - src), f);
		fprintf(f, "%s=%s\n", key, value);
		fwrite(le, 1, (size_t)(src + len - le), f);
	} else if (se) {
		fwrite(src, 1, (size_t)(se - src), f);
		if (se > src && se[-1] != '\n')
			fputc('\n', f);
		fprintf(f, "%s=%s\n", key, value);
		fwrite(se, 1, (size_t)(src + len - se), f);
	} else {
		fwrite(src, 1, len, f);
		if (len && src[len - 1] != '\n')
			fputc('\n', f);
		fprintf(f, "[%s]\n%s=%s\n", section, key, value);
	}
	free(s);
	const int ok = fclose(f) == 0 && rename(tmp, path) == 0;
	if (ok)
		chmod(path, 0666);
	return ok;
}
