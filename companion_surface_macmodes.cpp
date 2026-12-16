// Modes presets and INPUTS / MIX of eMotion's mixer views on macOS (the Windows side is in
// companion_surface.c). On the Mac the views' mapper (WCMapperOverview_App_LV) lives in
// Modules/SurfaceDriver_App.bundle/Contents/MacOS/libSurfaceDriver_RxLib.a, a dylib despite its name,
// which exports its C++ symbols: the vtables, MapSurfaceEventToMappingStates (the view's handler of a
// click in its Modes panel), GetInternalMapValue_InMixBtnChanged, g_pRx_App (the app object that owns
// the views). So the driver works by name: no heap scan. The views are reached from g_pRx_App through
// a few pointers (bounded), the members that move between builds are read from eMotion's own code
// (x86_64 and arm64), with the values of eMotion 17.10.50 as the fallback. Everything runs on eMotion's
// GUI thread, on demand (the module's requests), and only for a few milliseconds.
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/mach_vm.h>
#include <malloc/malloc.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <string>
#include <unordered_set>
#include <vector>

extern "C" void probe_log_c(const char *fmt, ...);

namespace {

const int kMaxMappers = 8;

struct State {
	bool resolved = false, symbolsOk = false;
	const struct mach_header_64 *mh = nullptr;
	void *const *vtLV = nullptr;  // address point of WCMapperOverview_App_LV's vtable (an object's first word)
	void *const *vtAll[4] = {};   // the classes a view can be: _LV, _MR, _SGStudio, the base
	unsigned sub[16] = {};        // offsets of a view's base subobjects
	int nSub = 0;
	int slot = -1;                // MapSurfaceEventToMappingStates in it
	void *getMix = nullptr;       // GetInternalMapValue_InMixBtnChanged(WSSurfaceCommand&) const
	void **root = nullptr;        // &g_pRx_App
	void *const *recVt = nullptr; // record_ovv_modes_presets' vtable address point
	unsigned viewOff = 0x100, dbOff = 0x8018, mixOff = 0x9cc2, accSlot = 2, loadSlot = 0xaf8;
	char how[96] = "";
	uint8_t *maps[kMaxMappers] = {};
	int views[kMaxMappers] = {};
	int count = 0;
	bool failed = false;
	uint64_t failAt = 0, findUs = 0;
	size_t findBytes = 0;
	char why[128] = "not searched yet";
} S;

uint64_t nowMs()
{
	static mach_timebase_info_data_t tb;
	if (!tb.denom)
		mach_timebase_info(&tb);
	return mach_absolute_time() * tb.numer / tb.denom / 1000000;
}

/** A pointer that may be a heap block of eMotion's (user space, 16-byte aligned). */
bool heapish(uintptr_t q)
{
	return q >= 0x100000000ull && q < 0x7fffffffffffull && !(q & 15);
}

/** Copy n bytes, failing instead of crashing on memory that went away. */
bool safeRead(const void *p, void *out, size_t n)
{
	mach_vm_size_t got = 0;
	return mach_vm_read_overwrite(mach_task_self(), (mach_vm_address_t)(uintptr_t)p, n, (mach_vm_address_t)(uintptr_t)out, &got) ==
		       KERN_SUCCESS &&
	       got == n;
}

const struct mach_header_64 *findImage(const char *sub, const char **path)
{
	for (uint32_t i = 0; i < _dyld_image_count(); i++) {
		const char *name = _dyld_get_image_name(i);
		if (name && strstr(name, sub)) {
			*path = name;
			return (const struct mach_header_64 *)_dyld_get_image_header(i);
		}
	}
	return nullptr;
}

// ── Members read from eMotion's code (the first suitable instruction of a known function) ──

/** A member a known function reads from this. x86_64: mov r64, [this + disp32] / cmpb $0, disp32(this)
 *  (this = rdi, or rbx after mov rbx, rdi), in its first 0x60 bytes. arm64: ldr / ldrb from this (x0 or
 *  a register it was moved to): [this, #imm], [this, w8] after mov w8, #imm, or through
 *  add xd, this, #imm / add xd, this, x8, until ret. Checked against arm64 and x86_64 17.10.50
 *  (tools/arm64_decode_check.py). 0 = not found. */
unsigned memberFromCode(const void *fn, bool byteCmp, unsigned lo, unsigned hi)
{
	if (!fn)
		return 0;
#if defined(__x86_64__)
	const uint8_t *c = (const uint8_t *)fn;
	bool rbxIsThis = false;
	for (int i = 0; i + 8 < 0x60; i++) {
		if (c[i] == 0x48 && c[i + 1] == 0x89 && c[i + 2] == 0xfb) // mov rbx, rdi
			rbxIsThis = true;
		if (byteCmp && c[i] == 0x80 && (c[i + 1] == 0xbf || (rbxIsThis && c[i + 1] == 0xbb)) && c[i + 6] == 0x00) {
			const uint32_t d = *(const uint32_t *)(c + i + 2);
			if (d >= lo && d < hi)
				return d;
		}
		if (!byteCmp && (c[i] == 0x48 || c[i] == 0x4c) && c[i + 1] == 0x8b && (c[i + 2] & 0xc0) == 0x80 &&
		    ((c[i + 2] & 7) == 7 || (rbxIsThis && (c[i + 2] & 7) == 3))) {
			const uint32_t d = *(const uint32_t *)(c + i + 3);
			if (d >= lo && d < hi)
				return d;
		}
	}
#elif defined(__aarch64__)
	const uint32_t *w = (const uint32_t *)fn;
	uint32_t isThis = 1u, hasImm = 0, hasBase = 0; // bit r: xr holds this / a constant / this + base[r]
	uint32_t imm[32] = {}, base[32] = {};
	for (int i = 0; i < 64; i++) {
		const uint32_t ins = w[i];
		if (ins == 0xd65f03c0) // ret
			break;
		const unsigned rd = ins & 31, rn = (ins >> 5) & 31, rm = (ins >> 16) & 31;
		if ((ins & 0xffe0ffe0) == 0xaa0003e0) { // mov xd, xm
			if (isThis >> rm & 1)
				isThis |= 1u << rd;
			continue;
		}
		if ((ins & 0x7f800000) == 0x52800000) { // movz wd / xd, #imm16, lsl #hw
			imm[rd] = ((ins >> 5) & 0xffff) << (((ins >> 21) & 3) * 16);
			hasImm |= 1u << rd;
			isThis &= ~(1u << rd);
			hasBase &= ~(1u << rd);
			continue;
		}
		if ((ins & 0xff800000) == 0x91000000) { // add xd, xn, #imm12 {, lsl #12}
			const uint32_t v = ((ins >> 10) & 0xfff) << ((ins >> 22 & 1) ? 12 : 0);
			if (isThis >> rn & 1) {
				base[rd] = v;
				hasBase |= 1u << rd;
			} else if (hasBase >> rn & 1) {
				base[rd] = base[rn] + v;
				hasBase |= 1u << rd;
			}
			continue;
		}
		if ((ins & 0xffe0fc00) == 0x8b000000) { // add xd, xn, xm
			if ((isThis >> rn & 1) && (hasImm >> rm & 1)) {
				base[rd] = imm[rm];
				hasBase |= 1u << rd;
			} else if ((isThis >> rm & 1) && (hasImm >> rn & 1)) {
				base[rd] = imm[rn];
				hasBase |= 1u << rd;
			}
			continue;
		}
		bool known = false;
		uint32_t v = 0;
		if ((ins & 0xffc00000) == (byteCmp ? 0x39400000u : 0xf9400000u)) { // ldrb / ldr x, [xn, #imm]
			const uint32_t off = ((ins >> 10) & 0xfff) * (byteCmp ? 1 : 8);
			if (isThis >> rn & 1) {
				v = off;
				known = true;
			} else if (hasBase >> rn & 1) {
				v = base[rn] + off;
				known = true;
			}
		} else if ((ins & 0xffe0fc00) == (byteCmp ? 0x38606800u : 0xf8606800u)) { // ldrb / ldr x, [xn, xm]
			if ((hasImm >> rm & 1) && (isThis >> rn & 1)) {
				v = imm[rm];
				known = true;
			} else if ((hasImm >> rm & 1) && (hasBase >> rn & 1)) {
				v = base[rn] + imm[rm];
				known = true;
			}
		}
		if (known && v >= lo && v < hi)
			return v;
		if ((ins & 0x3b000000) == 0x39000000 || (ins & 0x3b200c00) == 0x38200800) { // a load / store: rt is no longer what we knew
			isThis &= ~(1u << rd);
			hasImm &= ~(1u << rd);
			hasBase &= ~(1u << rd);
		}
	}
#endif
	return 0;
}

/** The vftable byte offsets of a function's virtual calls, in order. x86_64: call [r + disp8 / disp32].
 *  arm64: blr xr after ldr xr, [x, #imm] (within 4 instructions), until ret. */
std::vector<unsigned> vcallsFromCode(const void *fn, int maxBytes)
{
	std::vector<unsigned> out;
	if (!fn)
		return out;
#if defined(__x86_64__)
	const uint8_t *c = (const uint8_t *)fn;
	for (int i = 0; i + 6 < maxBytes; i++) {
		if (c[i] == 0xff && (c[i + 1] & 0xf8) == 0x50 && (c[i + 1] & 7) != 4) // call [r + disp8]
			out.push_back(c[i + 2]);
		else if (c[i] == 0xff && (c[i + 1] & 0xf8) == 0x90 && (c[i + 1] & 7) != 4) // call [r + disp32]
			out.push_back(*(const uint32_t *)(c + i + 2));
	}
#elif defined(__aarch64__)
	const uint32_t *w = (const uint32_t *)fn;
	for (int i = 0; i < maxBytes / 4; i++) {
		if (w[i] == 0xd65f03c0)
			break;
		if ((w[i] & 0xfffffc1f) != 0xd63f0000) // blr xr
			continue;
		const unsigned r = (w[i] >> 5) & 31;
		for (int k = i - 1; k >= 0 && k >= i - 4; k--)
			if ((w[k] & 0xffc00000) == 0xf9400000 && (w[k] & 31) == r) {
				out.push_back(((w[k] >> 10) & 0xfff) * 8);
				break;
			}
	}
#endif
	return out;
}

/** A class's vtable address point from its exported typeinfo: in __DATA_CONST / __DATA __const, the
 *  word after the offset-to-top (0) that points to the typeinfo. */
void *const *vtableFromTypeinfo(const struct mach_header_64 *mh, const void *ti)
{
	static const char *const segs[][2] = {{"__DATA_CONST", "__const"}, {"__DATA", "__const"}, {"__DATA", "__data"}};
	for (auto &s : segs) {
		unsigned long size = 0;
		const uint8_t *p = getsectiondata(mh, s[0], s[1], &size);
		if (!p)
			continue;
		for (unsigned long o = 8; o + 8 <= size; o += 8)
			if (*(const void *const *)(p + o) == ti && *(const uintptr_t *)(p + o - 8) == 0)
				return (void *const *)(p + o + 8);
	}
	return nullptr;
}

void resolve()
{
	if (S.resolved)
		return;
	S.resolved = true;
	const char *path = nullptr;
	S.mh = findImage("libSurfaceDriver_RxLib", &path);
	if (!S.mh) {
		snprintf(S.why, sizeof S.why, "libSurfaceDriver_RxLib not loaded");
		return;
	}
	void *h = dlopen(path, RTLD_NOLOAD | RTLD_LAZY);
	if (!h) {
		snprintf(S.why, sizeof S.why, "libSurfaceDriver_RxLib: dlopen failed");
		return;
	}
	void *vtLV = dlsym(h, "_ZTV23WCMapperOverview_App_LV"), *vtBase = dlsym(h, "_ZTV20WCMapperOverview_App");
	void *disp = dlsym(h, "_ZN20WCMapperOverview_App30MapSurfaceEventToMappingStatesEPK14WSSurfaceEvent");
	S.getMix = dlsym(h, "_ZNK20WCMapperOverview_App35GetInternalMapValue_InMixBtnChangedER16WSSurfaceCommand");
	S.root = (void **)dlsym(h, "g_pRx_App");
	void *loadPreset = dlsym(h, "_ZN20WCMapperOverview_App21LoadModesPresetFromDbEi");
	const void *recTi = dlsym(h, "_ZTIN14MixerDataLayer11SchemaTypes24record_ovv_modes_presetsE");
	if (!vtLV || !vtBase || !disp || !S.root) {
		snprintf(S.why, sizeof S.why, "symbols missing (vtable %p, base %p, handler %p, app %p)", vtLV, vtBase, disp, (void *)S.root);
		return;
	}
	S.vtLV = (void *const *)((const uint8_t *)vtLV + 16);
	static const char *const kinds[] = {"_ZTV23WCMapperOverview_App_LV", "_ZTV23WCMapperOverview_App_MR", "_ZTV29WCMapperOverview_App_SGStudio",
					    "_ZTV20WCMapperOverview_App"};
	for (int k = 0; k < 4; k++)
		if (void *v = dlsym(h, kinds[k]))
			S.vtAll[k] = (void *const *)((const uint8_t *)v + 16);
	// Where a mapper's base subobjects sit (interface pointers to a view point there): in each class's
	// vtable group, the secondary vtables carry the class's typeinfo after a negative offset-to-top.
	static const char *const tis[] = {"_ZTI23WCMapperOverview_App_LV", "_ZTI23WCMapperOverview_App_MR", "_ZTI29WCMapperOverview_App_SGStudio",
					  "_ZTI20WCMapperOverview_App"};
	for (int k = 0; k < 4; k++) {
		const void *ti = dlsym(h, tis[k]);
		if (!ti || !S.vtAll[k])
			continue;
		static uintptr_t w[0x800];
		size_t nw = 0x800;
		while (nw >= 0x80 && !safeRead(S.vtAll[k], w, nw * sizeof w[0])) // the group may end near the segment's end
			nw /= 2;
		for (size_t j = 1; j < nw && nw >= 0x80 && S.nSub < 16; j++)
			if (w[j] == (uintptr_t)ti) {
				const intptr_t ott = (intptr_t)w[j - 1];
				bool have = false;
				for (int q = 0; q < S.nSub; q++)
					have = have || S.sub[q] == (unsigned)-ott;
				if (ott < 0 && ott > -0x40000 && !have)
					S.sub[S.nSub++] = (unsigned)-ott;
			}
	}
	void *const *vb = (void *const *)((const uint8_t *)vtBase + 16);
	for (int k = 0; k < 800 && S.slot < 0; k++)
		if (vb[k] == disp)
			S.slot = k;
	if (S.slot < 0) {
		snprintf(S.why, sizeof S.why, "MapSurfaceEventToMappingStates not in the vftable");
		return;
	}
	S.recVt = recTi ? vtableFromTypeinfo(S.mh, recTi) : nullptr;
	// Members from the code: the view id (the dispatcher compares a message's destination with it),
	// the MIX flag (its getter), the data layer (LoadModesPresetFromDb) and the two calls made on it.
	char from[96] = "";
	if (unsigned v = memberFromCode(S.getMix, true, 0x4000, 0x20000)) {
		S.mixOff = v;
		strcat(from, " MIX");
	}
	if (unsigned v = memberFromCode(loadPreset, false, 0x4000, 0x20000)) {
		S.dbOff = v;
		strcat(from, " data layer");
	}
	// The record loader is the first large vftable call; the call just before it fetched the accessor.
	std::vector<unsigned> calls = vcallsFromCode(loadPreset, 0x300);
	for (size_t k = 1; k < calls.size(); k++)
		if (calls[k] >= 0x400 && calls[k] < 0x4000 && !(calls[k] & 7) && calls[k - 1] >= 8 && calls[k - 1] <= 0x40 && !(calls[k - 1] & 7)) {
			S.loadSlot = calls[k];
			S.accSlot = calls[k - 1] / 8;
			strcat(from, " calls");
			break;
		}
	snprintf(S.how, sizeof S.how, "symbols; from the code:%s", from[0] ? from : " nothing (17.10.50 values)");
	S.symbolsOk = true;
	probe_log_c("MODES (mac) slot %d, MIX +%#x, data layer +%#x (calls %#x / %#x), record vftable %p, %d subobject(s), %s", S.slot, S.mixOff,
		    S.dbOff, S.accSlot * 8, S.loadSlot, (const void *)S.recVt, S.nSub, S.how);
}

/** A function pointer read from eMotion's objects that really is code of a loaded image. */
bool isCode(const void *f)
{
	Dl_info info;
	return f && dladdr(f, &info) && info.dli_fbase;
}

bool isMapperVt(const void *vt)
{
	for (auto v : S.vtAll)
		if (v && v == vt)
			return true;
	return false;
}

bool isMapper(const void *p)
{
	return p && heapish((uintptr_t)p) && malloc_size(p) >= 0x4000 && isMapperVt(*(void *const *const *)p);
}

/** A pointer to one of a mapper's base subobjects (an interface pointer): the view it belongs to.
 *  malloc_size only (no system call): it is 0 for anything that is not a block's start. */
uint8_t *mapperOf(uintptr_t q)
{
	for (int k = 0; k < S.nSub; k++)
		if (q > S.sub[k] && isMapper((const void *)(q - S.sub[k])))
			return (uint8_t *)(q - S.sub[k]);
	return nullptr;
}

/** The views, reached from g_pRx_App through at most 4 levels of heap pointers (bounded: 4 MB read,
 *  20000 blocks), then their view id: the 32-bit member holding 0 / 1 / 27 in Mixer 1 / 2 / All. */
void findMappers()
{
	const uint64_t t0 = nowMs();
	S.count = 0;
	S.findBytes = 0;
	void *root = nullptr;
	if (!safeRead(S.root, &root, sizeof root) || !root) {
		snprintf(S.why, sizeof S.why, "g_pRx_App is empty");
		return;
	}
	std::vector<uintptr_t> frontier{(uintptr_t)root}, next;
	std::unordered_set<uintptr_t> seen{(uintptr_t)root};
	size_t blocks = 0;
	std::vector<uint8_t> buf;
	for (int depth = 0; depth < 6 && !frontier.empty() && S.count < kMaxMappers; depth++) {
		next.clear();
		for (uintptr_t p : frontier) {
			size_t n = malloc_size((const void *)p);
			if (!n && depth == 0)
				n = 0x1000;
			if (n > 0x100000)
				n = 0x100000;
			if (!n || S.findBytes + n > (4u << 20) || ++blocks > 20000)
				continue;
			buf.resize(n);
			if (!safeRead((const void *)p, buf.data(), n))
				continue;
			S.findBytes += n;
			for (size_t o = 0; o + 8 <= n; o += 8) {
				const uintptr_t q = *(const uintptr_t *)(buf.data() + o);
				if (!heapish(q) || !seen.insert(q).second)
					continue;
				uint8_t *m = isMapper((const void *)q) ? (uint8_t *)q : mapperOf(q);
				if (m) {
					bool dup = false;
					for (int k = 0; k < S.count; k++)
						dup = dup || S.maps[k] == m;
					if (!dup && S.count < kMaxMappers) {
						S.maps[S.count++] = m;
						next.push_back((uintptr_t)m); // a view points to its peers (the other mixer, the All page)
					}
				} else if (malloc_size((const void *)q)) {
					next.push_back(q);
				}
			}
		}
		frontier.swap(next);
	}
	// The view id: one offset where every view holds 0, 1 or 27, two of them at least differing.
	int viewOff = -1;
	for (unsigned off = 0x40; off < 0x800 && S.count >= 2; off += 4) {
		unsigned seenIds = 0;
		bool ok = true;
		for (int i = 0; i < S.count && ok; i++) {
			const int32_t v = *(const int32_t *)(S.maps[i] + off);
			ok = v == 0 || v == 1 || v == 27;
			const unsigned bit = v == 27 ? 4u : 1u << v;
			ok = ok && !(seenIds & bit);
			seenIds |= bit;
		}
		if (ok && (seenIds & 3) == 3) {
			if (viewOff >= 0) { // two candidates: keep the build's known one if it is among them
				viewOff = S.viewOff == off || S.viewOff == (unsigned)viewOff ? (int)S.viewOff : -2;
				break;
			}
			viewOff = (int)off;
		}
	}
	if (viewOff >= 0)
		S.viewOff = (unsigned)viewOff;
	for (int i = 0; i < S.count; i++)
		S.views[i] = *(const int32_t *)(S.maps[i] + S.viewOff);
	S.findUs = nowMs() - t0;
	snprintf(S.why, sizeof S.why, S.count ? "ok" : "no mixer views reachable from g_pRx_App");
	S.failed = !S.count;
	S.failAt = nowMs();
	probe_log_c("MODES (mac) %d view(s) in %llu ms (%zu KB read, %zu blocks), view id at +%#x%s", S.count, (unsigned long long)S.findUs,
		    S.findBytes >> 10, blocks, S.viewOff, viewOff >= 0 ? " (found)" : " (17.10.50 value)");
	for (int i = 0; i < S.count; i++)
		probe_log_c("MODES (mac) view %d @ %p", S.views[i], (void *)S.maps[i]);
}

/** The views, searched for when needed (GUI thread); a search that found nothing waits 5 minutes. */
int ensure()
{
	resolve();
	if (!S.symbolsOk)
		return 0;
	for (int i = 0; i < S.count; i++)
		if (!isMapper(S.maps[i])) { // the views were rebuilt (another session)
			S.count = 0;
			S.failed = false;
			break;
		}
	if (!S.count && (!S.failed || nowMs() - S.failAt > 300000))
		findMappers();
	return S.count;
}

typedef uint64_t (*dispatch_fn)(void *self, const void *ev);
typedef int (*getter_fn)(const void *self, void *cmd);

} // namespace

extern "C" int cs_modes_count(void)
{
	return ensure();
}

extern "C" int cs_modes_mapper_for(int view)
{
	ensure();
	for (int i = 0; i < S.count; i++)
		if (S.views[i] == view)
			return i;
	return -1;
}

/** GUI thread: a Modes panel event (control 0x1b + n: preset n; 4 INPUTS, 5 MIX; type 5 = button). */
extern "C" int cs_modes_event(int i, int control, int type, double value)
{
	if (i < 0 || i >= ensure() || control < 0 || control > 0x23)
		return -1;
	uint8_t ev[0x200] = {};
	*(int16_t *)(ev + 0x20) = 2;                  // section: Modes
	*(uint16_t *)(ev + 0x22) = (uint16_t)control; // control: preset button, INPUTS / MIX...
	*(int16_t *)(ev + 0x2c) = (int16_t)type;      // event: 5 = button
	*(double *)(ev + 0x38) = value;               // 1 down, 0 up
	void *const *vt = *(void *const *const *)S.maps[i];
	if (!isCode(vt[S.slot]))
		return -2;
	((dispatch_fn)vt[S.slot])(S.maps[i], ev);
	probe_log_c("MODES (mac) event view %d control %d type %d value %g", S.views[i], control, type, value);
	return 0;
}

extern "C" int cs_modes_press(int i, int control)
{
	const int rc = cs_modes_event(i, control, 5, 1.0);
	return rc ? rc : cs_modes_event(i, control, 5, 0.0);
}

extern "C" void cs_vs_expect(int view, int preset); // companion_surface.c: the view state that follows tells where the preset is

extern "C" int cs_modes_dispatch(int i, int preset)
{
	if (preset < 1 || preset > 8 || i < 0 || i >= ensure())
		return -1;
	cs_vs_expect(S.views[i], preset);
	return cs_modes_event(i, 0x1b + preset, 5, 1.0); // a preset loads on the press
}

/** GUI thread: the session's preset names through view i's data layer. Returns how many were read. */
extern "C" int cs_modes_names(int i, char names[8][64])
{
	if (i < 0 || i >= ensure() || !S.recVt)
		return -1;
	void *db = *(void *const *)(S.maps[i] + S.dbOff);
	if (!db || !heapish((uintptr_t)db)) // an IMixerDataLayer interface pointer (inside its object)
		return -2;
	// Checked before every call: a wrong member or slot (a build not seen yet) gives an error, not a crash.
	void *const *dbVt = nullptr;
	if (!safeRead(db, &dbVt, sizeof dbVt) || !dbVt)
		return -2;
	void *accFn = nullptr;
	if (!safeRead(dbVt + S.accSlot, &accFn, sizeof accFn) || !isCode(accFn))
		return -2;
	typedef void *(*acc_fn)(void *, int);
	void *acc = ((acc_fn)accFn)(db, 1);
	void *const *accVt = nullptr;
	void *loadFn = nullptr;
	if (!acc || !safeRead(acc, &accVt, sizeof accVt) || !accVt || !safeRead(accVt + S.loadSlot / 8, &loadFn, sizeof loadFn) ||
	    !isCode(loadFn))
		return -2;
	typedef bool (*load_fn)(void *, void *, int);
	load_fn load = (load_fn)loadFn;
	int got = 0;
	for (int id = 1; id <= 8; id++) {
		// The record as eMotion builds it before a load (LoadModesPresetFromDb on 17.10.50).
		alignas(16) uint8_t rec[0x100] = {};
		*(void *const **)rec = S.recVt;
		*(int32_t *)(rec + 0x08) = -100;
		*(int32_t *)(rec + 0x28) = -1;
		*(int32_t *)(rec + 0x2c) = -1;
		*(int32_t *)(rec + 0x30) = -1;
		*(int32_t *)(rec + 0x34) = 1;
		names[id - 1][0] = 0;
		if (!load(acc, rec, id))
			continue;
		std::string *s = reinterpret_cast<std::string *>(rec + 0x10); // same libc++ as eMotion
		if (s->size() < 64) {
			memcpy(names[id - 1], s->c_str(), s->size() + 1);
			got++;
		}
		s->~basic_string();
	}
	return got;
}

/** Any thread: view's INPUT / MIX state (*active = 80-channel mode on, *mix = MIX shown). 0 when known. */
extern "C" int cs_modes_mix_layer(int view, int *active, int *mix)
{
	for (int i = 0; i < S.count; i++) {
		if (S.views[i] != view)
			continue;
		uint8_t b[2];
		if (!safeRead(S.maps[i] + S.mixOff - 1, b, 2))
			return -1;
		*active = b[0] == 1;
		*mix = b[1] != 0;
		return 0;
	}
	return -1;
}

/** One line for `compat`. */
extern "C" void cs_modes_info(char *out, size_t cap)
{
	snprintf(out, cap, "%s: %s, slot %d, view id +%#x, MIX +%#x, data layer +%#x (calls %#x / %#x), %d view(s), search %llu ms / %zu KB",
		 S.count ? "ok" : S.why, S.how[0] ? S.how : "symbols not read yet", S.slot, S.viewOff, S.mixOff, S.dbOff, S.accSlot * 8,
		 S.loadSlot, S.count, (unsigned long long)S.findUs, S.findBytes >> 10);
}
