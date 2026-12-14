/*
 * mono-profiler-gnmethods.dll: Mono profiler (Windows x64 for Unity's runtime; x86 for Wine Mono's, 32-bit .NET
 * Framework games: build.sh) that lists the managed methods the runtime
 * JIT-compiled and writes them to a local file.
 *   MONO_PROFILE=gnmethods:<output dir>[,interval=SEC]
 * Output: <output dir>/<exe>.<FILETIME>.gnm, one record per assembly and one record (assembly id,
 * MethodDef token, score 1) per compiled method (extension kind 8 version 1). Generic instances share their
 * definition's token; their type arguments go in kind 8 version 2 records (ginst.h), once per distinct instance.
 * All runtime calls happen in the jit_done callback, on the compiling thread: it reads the method token,
 * describes a generic instance's type arguments and, the first time an image is seen, copies the image's id and
 * path. The writer thread (every interval, default 60 s, below normal priority, 64 KB stack) and the
 * runtime-shutdown write use only this file's own tables and append what is new since the last write.
 * No C runtime: KERNEL32 and the Mono embedding API only. Tables live in reserved regions, committed as
 * they grow; nothing is freed or moved.
 * Type arguments: class arguments through exported functions (Unity's mono_unity_class_get_generic_*; upstream Mono:
 * the class's generic context, see up_type_definition); method
 * arguments have no exported accessor and are read from the method's generic context (ginst.h), only on a
 * Mono 5 or 6 runtime and only while that structure agrees with the exported functions on every compiled method
 * of a generic class (one disagreement turns kind 8 version 2 off for the session). The functions beyond the
 * imports are looked up in the runtime at start; without them there are no version 2 records.
 * Licensed under the MIT license.
 */
#include <windows.h>
#include <stdint.h>
#include "ginst.h"

typedef struct _MonoProfiler MonoProfiler;
typedef struct _MonoProfilerDesc *MonoProfilerHandle;
typedef struct _MonoMethod MonoMethod;
typedef struct _MonoClass MonoClass;
typedef struct _MonoImage MonoImage;
typedef struct _MonoJitInfo MonoJitInfo;

#define MONO_API_IMPORT __declspec(dllimport)
MONO_API_IMPORT MonoProfilerHandle mono_profiler_create (MonoProfiler *prof);
MONO_API_IMPORT void mono_profiler_set_runtime_initialized_callback (MonoProfilerHandle h, void (*cb) (MonoProfiler *));
MONO_API_IMPORT void mono_profiler_set_runtime_shutdown_end_callback (MonoProfilerHandle h, void (*cb) (MonoProfiler *));
MONO_API_IMPORT void mono_profiler_set_jit_done_callback (MonoProfilerHandle h, void (*cb) (MonoProfiler *, MonoMethod *, MonoJitInfo *));
MONO_API_IMPORT MonoClass *mono_method_get_class (MonoMethod *method);
MONO_API_IMPORT uint32_t mono_method_get_token (MonoMethod *method);
MONO_API_IMPORT MonoImage *mono_class_get_image (MonoClass *klass);
MONO_API_IMPORT const char *mono_image_get_guid (MonoImage *image);
MONO_API_IMPORT const char *mono_image_get_filename (MonoImage *image);
MONO_API_IMPORT int mono_image_is_dynamic (MonoImage *image);

#define MAX_IMAGES 2048
#define MAX_PATH_BYTES 1024              /* longer paths: the image is skipped */
#define PATHS_BYTES ((SIZE_T)MAX_IMAGES * MAX_PATH_BYTES)
#ifdef _WIN64
#define MAX_ENTRIES (32u << 20)          /* 256 MB reserved, committed in COMMIT_STEP pieces */
#else
#define MAX_ENTRIES (4u << 20)           /* 32-bit process: 32 MB of its address space */
#endif
#define COMMIT_STEP (64u << 10)
#define OUT_BUF 65536
#define MAX_INSTANCES (1u << 17)         /* distinct generic instances per session */
#define INSTANCE_SLOTS (MAX_INSTANCES * 2)
#define INSTANCE_BYTES (16u << 20)       /* descriptions, reserved, committed in COMMIT_STEP pieces */

typedef struct {
	MonoImage *image;
	uint64_t id;
	int32_t valid;  /* 1: file-backed with a MVID; else -(skip kind) */
	uint32_t path_len;
	char *path;     /* in the paths region */
} Image;

typedef struct {
	uint32_t image;
	uint32_t token;
} Entry;

static struct {
	char name [MAX_PATH * 2];
	DWORD interval_ms;
	volatile LONG stopped;
	SRWLOCK lock;                  /* appends to images and entries */
	SRWLOCK write_lock;            /* one file write at a time */
	Image images [MAX_IMAGES];     /* entries below nimages never change */
	volatile uint32_t nimages;
	char *paths;                   /* MAX_IMAGES * MAX_PATH_BYTES, committed per image */
	Entry *entries;                /* MAX_ENTRIES reserved, committed up to committed_bytes */
	uint64_t committed_bytes;
	volatile uint32_t nentries;
	uint32_t written_images, written_entries;
	HANDLE file;
	int failed;
	uint8_t out [OUT_BUF];
	uint32_t out_len;
	/* generic instances: distinct descriptions (ginst.h), added by jit_done under lock */
	GiApi api;
	volatile int32_t gi_state;     /* GI_STATE_*: off for the session on a layout disagreement or a full table */
	volatile LONG runtime_checked, runtime_ok;
	GiSet insts;
	int slots_committed;
	uint64_t entries_committed, bytes_committed;
	uint32_t written_insts;
	GiWriter writer;
	uint8_t record [GI_RECORD_BYTES];
} G;

/* the compiler may emit these for copies and zeroing */
void *
memcpy (void *d, const void *s, size_t n)
{
	uint8_t *dd = d;
	const uint8_t *ss = s;
	while (n--)
		*dd++ = *ss++;
	return d;
}

void *
memset (void *d, int c, size_t n)
{
	uint8_t *dd = d;
	while (n--)
		*dd++ = (uint8_t)c;
	return d;
}

BOOL WINAPI
DllEntry (HINSTANCE h, DWORD reason, LPVOID reserved)
{
	return TRUE;
}

static size_t
str_len (const char *s, size_t max)
{
	size_t n = 0;
	while (n < max && s [n])
		n ++;
	return n;
}

/* appends s to buf of size cap at *pos */
static void
str_add (char *buf, size_t cap, size_t *pos, const char *s)
{
	while (*s && *pos + 1 < cap)
		buf [(*pos) ++] = *s ++;
	buf [*pos] = 0;
}

static void
u64_add (char *buf, size_t cap, size_t *pos, uint64_t v, uint32_t base)
{
	char t [24];
	int n = 0;
	do {
		uint32_t d = (uint32_t)(v % base);
		t [n ++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
		v /= base;
	} while (v);
	while (n && *pos + 1 < cap)
		buf [(*pos) ++] = t [-- n];
	buf [*pos] = 0;
}

static __attribute__ ((noinline)) void
note (const char *a, const char *b, uint32_t token)
{
	char line [256];
	size_t p = 0;
	str_add (line, sizeof (line), &p, "gnmethods | ");
	str_add (line, sizeof (line), &p, a);
	str_add (line, sizeof (line), &p, b);
	if (token) {
		str_add (line, sizeof (line), &p, " 0x");
		u64_add (line, sizeof (line), &p, token, 16);
	}
	OutputDebugStringA (line);
}

enum { SKIP_NO_METHOD = 1, SKIP_TOKEN, SKIP_NO_CLASS, SKIP_NO_IMAGE, SKIP_DYNAMIC, SKIP_NO_GUID, SKIP_NO_PATH, SKIP_FULL,
	SKIP_GI_TYPE, SKIP_GI_LAYOUT, SKIP_GI_SIZE, SKIP_GI_IMAGE, SKIP_GI_FULL, SKIP_KINDS };
static const char skip_names [SKIP_KINDS][56] = {
	"", "no method", "token not a MethodDef (wrapper or dynamic method)", "no class", "no image",
	"dynamic image", "image without MVID", "image without usable file name", "table full",
	"generic instance: type argument not recorded", "generic instance: method arguments not readable",
	"generic instance: description too long", "generic instance: argument image", "generic instance: table full"
};
static volatile LONG skip_seen [SKIP_KINDS];

/* one debug line the first time each kind of skip happens */
static __attribute__ ((noinline)) void
skip (int kind, uint32_t token)
{
	if (kind > 0 && kind < SKIP_KINDS && !InterlockedExchange (&skip_seen [kind], 1))
		note ("skipping methods: ", skip_names [kind], token);
}

static int
hexval (char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

/* assembly id: first 8 bytes of the MVID in GUID byte order, little-endian u64 */
static int
assembly_id (const char *g, uint64_t *id)
{
	/* "XXXXXXXX-XXXX-XXXX-...": Data1, Data2, Data3 little endian -> d1 | d2 << 32 | d3 << 48 */
	static const int start [3] = { 0, 9, 14 }, len [3] = { 8, 4, 4 };
	uint64_t part [3];
	if (!g || str_len (g, 19) < 19 || g [8] != '-' || g [13] != '-' || g [18] != '-')
		return 0;
	for (int k = 0; k < 3; ++k) {
		part [k] = 0;
		for (int i = 0; i < len [k]; ++i) {
			int v = hexval (g [start [k] + i]);
			if (v < 0)
				return 0;
			part [k] = part [k] << 4 | (uint64_t)v;
		}
	}
	*id = part [0] | part [1] << 32 | part [2] << 48;
	if (*id == UINT64_MAX)
		*id = UINT64_MAX - 1;
	return 1;
}

static int
find_image (MonoImage *image, uint32_t from, uint32_t to)
{
	for (uint32_t i = from; i < to; ++i)
		if (G.images [i].image == image)
			return (int)i;
	return -1;
}

/* image index; the first sighting copies the id and path */
static __attribute__ ((noinline)) int
image_index (MonoImage *image)
{
	uint32_t n = G.nimages;
	MemoryBarrier ();
	int i = find_image (image, 0, n);
	if (i >= 0)
		return i;
	int32_t valid = 1;
	uint64_t id = 0;
	const char *path = NULL;
	size_t plen = 0;
	if (mono_image_is_dynamic (image))
		valid = -SKIP_DYNAMIC;
	else if (!assembly_id (mono_image_get_guid (image), &id))
		valid = -SKIP_NO_GUID;
	else if (!(path = mono_image_get_filename (image)) || !(plen = str_len (path, MAX_PATH_BYTES)) || plen >= MAX_PATH_BYTES)
		valid = -SKIP_NO_PATH;
	AcquireSRWLockExclusive (&G.lock);
	i = find_image (image, n, G.nimages);
	if (i < 0 && G.nimages < MAX_IMAGES) {
		Image *im = &G.images [G.nimages];
		im->image = image;
		im->id = id;
		im->valid = valid;
		im->path = G.paths + (SIZE_T)G.nimages * MAX_PATH_BYTES;
		im->path_len = 0;
		if (valid == 1) {
			if (VirtualAlloc (im->path, MAX_PATH_BYTES, MEM_COMMIT, PAGE_READWRITE)) {
				memcpy (im->path, path, plen);
				im->path [plen] = 0;
				im->path_len = (uint32_t)plen;
			} else {
				im->valid = -SKIP_FULL;
			}
		}
		i = (int)G.nimages;
		MemoryBarrier ();
		G.nimages = G.nimages + 1;
	}
	ReleaseSRWLockExclusive (&G.lock);
	return i;
}

/* image index for a generic instance description: file-backed images only */
static int
gi_image_index (void *image)
{
	int i = image ? image_index (image) : -1;
	return i >= 0 && G.images [i].valid == 1 ? i : -1;
}

static int
commit_more (uint8_t *base, uint64_t *committed, uint64_t need, uint64_t reserved)
{
	while (need > *committed) {
		if (*committed + COMMIT_STEP > reserved || !VirtualAlloc (base + *committed, COMMIT_STEP, MEM_COMMIT, PAGE_READWRITE))
			return 0;
		*committed += COMMIT_STEP;
	}
	return 1;
}

/* GiSet grow: the slot table at the first instance, then entries and description bytes in COMMIT_STEP pieces */
static int
grow_instances (void *ctx, uint32_t need_entries, uint64_t need_bytes)
{
	if (!G.slots_committed)
		G.slots_committed = VirtualAlloc (G.insts.slots, INSTANCE_SLOTS * sizeof (uint32_t), MEM_COMMIT, PAGE_READWRITE) ? 1 : -1;
	return G.slots_committed == 1 &&
		commit_more ((uint8_t *)G.insts.entries, &G.entries_committed, (uint64_t)need_entries * sizeof (GiEntry),
			(uint64_t)MAX_INSTANCES * sizeof (GiEntry)) &&
		commit_more (G.insts.bytes, &G.bytes_committed, need_bytes, INSTANCE_BYTES);
}

/* Mono 5.x or 6.x: the generic context and instance layout of ginst.h; asked once */
static int
known_runtime (void)
{
	if (G.runtime_checked)
		return G.runtime_ok;
	if (InterlockedCompareExchange (&G.runtime_checked, 1, 0))
		return G.runtime_ok;
	char *(*build_info) (void);
	void (*mono_free) (void *);
	HMODULE mono = NULL;
	int ok = 0;
	if (GetModuleHandleExA (GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			(LPCSTR)(void *)mono_method_get_token, &mono) &&
		(*(FARPROC *)&build_info = GetProcAddress (mono, "mono_get_runtime_build_info")) &&
		(*(FARPROC *)&mono_free = GetProcAddress (mono, "mono_free"))) {
		char *v = build_info ();
		ok = v && (v [0] == '5' || v [0] == '6') && v [1] == '.';
		if (v) {
			note ("runtime ", v, 0);
			mono_free (v);
		}
	}
	if (!ok)
		note ("generic instances off: ", "not a Mono 5 or 6 runtime", 0);
	InterlockedExchange (&G.runtime_ok, ok);
	return ok;
}

static void lock_tables (void) { AcquireSRWLockExclusive (&G.lock); }
static void unlock_tables (void) { ReleaseSRWLockExclusive (&G.lock); }

/* the type arguments of a compiled generic instance, once per distinct instance (gi_record) */
static void
record_instance (MonoMethod *method)
{
	int r = gi_record (&G.api, &G.insts, &G.gi_state, method, lock_tables, unlock_tables);
	if (r >= 0 || r == GI_OFF)
		return;
	static const int kinds [] = { 0, SKIP_GI_TYPE, SKIP_GI_LAYOUT, SKIP_GI_SIZE, SKIP_GI_IMAGE };
	if (r == GI_FULL)
		note ("generic instances off: ", "table full", 0);
	else if (-r < (int)(sizeof (kinds) / sizeof (kinds [0])))
		skip (kinds [-r], mono_method_get_token (method));
}

static void
jit_done (MonoProfiler *prof, MonoMethod *method, MonoJitInfo *jinfo)
{
	if (G.stopped)
		return;
	if (!method) {
		skip (SKIP_NO_METHOD, 0);
		return;
	}
	uint32_t token = mono_method_get_token (method);
	if ((token >> 24) != 0x06 || !(token & 0xffffff)) {
		skip (SKIP_TOKEN, token);
		return;
	}
	MonoClass *klass = mono_method_get_class (method);
	if (!klass) {
		skip (SKIP_NO_CLASS, token);
		return;
	}
	MonoImage *img = mono_class_get_image (klass);
	if (!img) {
		skip (SKIP_NO_IMAGE, token);
		return;
	}
	int image = image_index (img);
	if (image < 0) {
		skip (SKIP_FULL, token);
		return;
	}
	if (G.images [image].valid != 1) {
		skip (-G.images [image].valid, token);
		return;
	}
	AcquireSRWLockExclusive (&G.lock);
	uint32_t n = G.nentries;
	uint64_t need = (uint64_t)(n + 1) * sizeof (Entry);
	if (n < MAX_ENTRIES && need > G.committed_bytes) {
		/* once per COMMIT_STEP bytes of entries */
		if (VirtualAlloc ((uint8_t *)G.entries + G.committed_bytes, COMMIT_STEP, MEM_COMMIT, PAGE_READWRITE))
			G.committed_bytes += COMMIT_STEP;
	}
	if (n < MAX_ENTRIES && need <= G.committed_bytes) {
		G.entries [n].image = (uint32_t)image;
		G.entries [n].token = token;
		MemoryBarrier ();
		G.nentries = n + 1;
		ReleaseSRWLockExclusive (&G.lock);
	} else {
		ReleaseSRWLockExclusive (&G.lock);
		skip (SKIP_FULL, token);
	}
	if (G.api.image_index)
		record_instance (method);
}

static void
flush_out (void)
{
	DWORD done = 0;
	if (G.out_len && !G.failed && (!WriteFile (G.file, G.out, G.out_len, &done, NULL) || done != G.out_len))
		G.failed = 1;
	G.out_len = 0;
}

static void
out (const void *p, uint32_t n)
{
	const uint8_t *s = p;
	while (n) {
		if (G.out_len == OUT_BUF)
			flush_out ();
		uint32_t k = OUT_BUF - G.out_len < n ? OUT_BUF - G.out_len : n;
		memcpy (G.out + G.out_len, s, k);
		G.out_len += k;
		s += k;
		n -= k;
	}
}

static void
out_entry (uint32_t offset)
{
	uint64_t f = UINT64_MAX;
	out (&f, 8);
	out (&offset, 4);
}

static uint64_t
image_id_of (uint32_t image)
{
	return G.images [image].id;
}

/* kind 8 version 2 records of the instances from..to (descriptions below ninsts never change) */
static void
write_instances (uint32_t from, uint32_t to)
{
	gi_writer_reset (&G.writer);
	for (uint32_t i = from; i < to; ++i) {
		const GiEntry *e = &G.insts.entries [i];
		const uint8_t *d = G.insts.bytes + e->offset;
		if (gi_writer_add (&G.writer, d, e->len))
			continue;
		out (G.record, gi_writer_finish (&G.writer, image_id_of, G.record));
		gi_writer_reset (&G.writer);
		gi_writer_add (&G.writer, d, e->len);
	}
	out (G.record, gi_writer_finish (&G.writer, image_id_of, G.record));
}

/* no runtime calls: appends the tail of the tables filled by jit_done */
static void
map_write (void)
{
	static const uint8_t zero [4];
	static const uint8_t hdr [8] = { 8, 1, 0, 0, 16, 0, 0, 0 }; /* kind 8 v1, payload 16 */
	AcquireSRWLockExclusive (&G.write_lock);
	AcquireSRWLockShared (&G.lock);
	uint32_t n = G.nentries, nimages = G.nimages, ninsts = G.insts.n;
	ReleaseSRWLockShared (&G.lock);
	if (G.failed || (n == G.written_entries && nimages == G.written_images && ninsts == G.written_insts)) {
		ReleaseSRWLockExclusive (&G.write_lock);
		return;
	}
	if (!G.file) {
		HANDLE f = CreateFileA (G.name, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
		if (f == INVALID_HANDLE_VALUE) {
			G.failed = 1;
			note ("could not open ", G.name, 0);
			ReleaseSRWLockExclusive (&G.write_lock);
			return;
		}
		G.file = f;
	}
	/* entries and images below the counts never change */
	for (uint32_t i = G.written_images; i < nimages; ++i) {
		Image *im = &G.images [i];
		if (im->valid != 1)
			continue;
		out_entry (0xffffffff);
		out (&im->id, 8);
		out (im->path, im->path_len + 1);
		/* every record starts at a file offset that is a multiple of 4 */
		out (zero, (4 - (12 + 8 + im->path_len + 1) % 4) % 4);
	}
	uint32_t score = 1;
	for (uint32_t i = G.written_entries; i < n; ++i) {
		Entry e = G.entries [i];
		out_entry (0xffffffdc);
		out (hdr, 8);
		out (&G.images [e.image].id, 8);
		out (&e.token, 4);
		out (&score, 4);
	}
	/* the images an instance names were added before it */
	write_instances (G.written_insts, ninsts);
	flush_out ();
	if (G.failed)
		note ("could not write ", G.name, 0);
	G.written_entries = n;
	G.written_images = nimages;
	G.written_insts = ninsts;
	ReleaseSRWLockExclusive (&G.write_lock);
}

static void
shutdown_end (MonoProfiler *prof)
{
	if (InterlockedExchange (&G.stopped, 1))
		return;
	map_write ();
	if (G.file)
		CloseHandle (G.file);
}

static DWORD WINAPI
writer_thread (void *arg)
{
	SetThreadPriority (GetCurrentThread (), THREAD_PRIORITY_BELOW_NORMAL);
	for (;;) {
		Sleep (G.interval_ms);
		if (G.stopped)
			break;
		map_write ();
	}
	return 0;
}

static void
runtime_initialized (MonoProfiler *prof)
{
	if (!CreateThread (NULL, 64 << 10, writer_thread, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL))
		note ("could not start the writer thread", "", 0);
}

#define LOOKUP(field, name) (*(FARPROC *)&api.field = GetProcAddress (mono, name))

/* a generic type definition: a TypeDef that owns GenericParam rows (metadata only; exported by Unity's and upstream
 * runtimes alike, unlike mono_class_is_generic) */
static uint32_t (*generic_param_row) (void *image, uint32_t token, uint32_t *owner);
static uint32_t (*gtd_type_token) (void *klass);
static int
class_is_gtd (void *klass)
{
	uint32_t token = gtd_type_token (klass), owner = 0;
	if ((token >> 24) != 0x02 || !(token & 0xffffff))
		return 0;
	return generic_param_row (mono_class_get_image (klass), token, &owner) != 0;
}

/*
 * Upstream Mono (Wine Mono) has no mono_unity_class_get_generic_*: the class arguments come from the class's generic
 * context (exported mono_class_get_context: &MonoGenericClass.context, or NULL for a class that is not an instance)
 * and the definition from the MonoGenericClass that holds it (class-internals.h: container_class, then context),
 * checked against the class's own type (a GENERICINST whose data is that MonoGenericClass) and its token. Called only
 * after known_runtime (Mono 5 or 6) and the layout check.
 */
static GiGenericContext *(*up_class_context) (void *klass);
static void *(*up_class_type) (void *klass);
static int (*up_type_type) (void *type);
static void *(*up_class_from_type) (void *type);

static GiGenericInst *
up_class_inst (void *klass)
{
	GiGenericContext *ctx = up_class_context (klass);
	GiGenericInst *inst = ctx ? ctx->class_inst : NULL;
	return inst && (inst->bits & 0x3fffff) && (inst->bits & 0x3fffff) <= GI_MAX_ARGS ? inst : NULL;
}

static uint32_t
up_argument_count (void *klass)
{
	GiGenericInst *inst = up_class_inst (klass);
	return inst ? inst->bits & 0x3fffff : 0;
}

static void *
up_argument_at (void *klass, uint32_t index)
{
	GiGenericInst *inst = up_class_inst (klass);
	return inst && index < (inst->bits & 0x3fffff) && inst->type_argv [index] ? up_class_from_type (inst->type_argv [index]) : NULL;
}

static void *
up_type_definition (void *klass)
{
	GiGenericContext *ctx = up_class_context (klass);
	if (!ctx)
		return NULL;
	void **gclass = (void **)ctx - 1;
	void *type = up_class_type (klass);
	if (!type || up_type_type (type) != GI_GENERICINST || *(void **)type != (void *)gclass)
		return NULL;
	void *def = gclass [0];
	return def && gtd_type_token (def) == gtd_type_token (klass) ? def : NULL;
}

/* the functions generic instance records need, looked up in the runtime (Unity's are not in every runtime);
 * G.api.image_index stays NULL, and nothing is recorded, when one is missing */
static void
setup_instances (void)
{
	GiApi api = { 0 };
	HMODULE mono = NULL;
	if (!GetModuleHandleExA (GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			(LPCSTR)(void *)mono_method_get_token, &mono)) {
		note ("generic instances off: ", "runtime module not found", 0);
		return;
	}
	api.method_get_class = (void *(*) (void *))(void *)mono_method_get_class;
	api.method_get_token = (uint32_t (*) (void *))(void *)mono_method_get_token;
	api.class_get_image = (void *(*) (void *))(void *)mono_class_get_image;
	LOOKUP (method_get_context, "mono_method_get_context");
	LOOKUP (class_get_context, "mono_class_get_context");
	LOOKUP (class_get_type_token, "mono_class_get_type_token");
	LOOKUP (class_get_type, "mono_class_get_type");
	LOOKUP (type_get_type, "mono_type_get_type");
	LOOKUP (class_from_mono_type, "mono_class_from_mono_type");
	LOOKUP (class_get_element_class, "mono_class_get_element_class");
	LOOKUP (class_get_rank, "mono_class_get_rank");
	LOOKUP (type_get_ptr_type, "mono_type_get_ptr_type");
	LOOKUP (unity_generic_argument_count, "mono_unity_class_get_generic_argument_count");
	LOOKUP (unity_generic_argument_at, "mono_unity_class_get_generic_argument_at");
	LOOKUP (unity_generic_type_definition, "mono_unity_class_get_generic_type_definition");
	*(FARPROC *)&generic_param_row = GetProcAddress (mono, "mono_metadata_get_generic_param_row");
	gtd_type_token = api.class_get_type_token;
	if (generic_param_row && gtd_type_token)
		api.class_is_generic = class_is_gtd;   /* optional: without it, recorded as before */
	if (!api.unity_generic_argument_count && !api.unity_generic_argument_at && !api.unity_generic_type_definition &&
		api.class_get_context && api.class_get_type && api.type_get_type && api.class_from_mono_type && gtd_type_token) {
		up_class_context = api.class_get_context;
		up_class_type = api.class_get_type;
		up_type_type = api.type_get_type;
		up_class_from_type = api.class_from_mono_type;
		api.unity_generic_argument_count = up_argument_count;
		api.unity_generic_argument_at = up_argument_at;
		api.unity_generic_type_definition = up_type_definition;
		note ("generic instances: ", "class arguments from the generic context (upstream Mono)", 0);
	}
	api.image_index = gi_image_index;
	api.runtime_known = known_runtime;
	if (!gi_api_complete (&api)) {
		note ("generic instances off: ", "runtime without the generic class functions", 0);
		return;
	}
	G.insts.slots = VirtualAlloc (NULL, INSTANCE_SLOTS * sizeof (uint32_t), MEM_RESERVE, PAGE_NOACCESS);
	G.insts.entries = VirtualAlloc (NULL, (SIZE_T)MAX_INSTANCES * sizeof (GiEntry), MEM_RESERVE, PAGE_NOACCESS);
	G.insts.bytes = VirtualAlloc (NULL, INSTANCE_BYTES, MEM_RESERVE, PAGE_NOACCESS);
	G.insts.nslots = INSTANCE_SLOTS;
	G.insts.max = MAX_INSTANCES;
	G.insts.bytes_max = INSTANCE_BYTES;
	G.insts.grow = grow_instances;
	if (!G.insts.slots || !G.insts.entries || !G.insts.bytes) {
		note ("generic instances off: ", "could not reserve memory", 0);
		return;
	}
	G.api = api;
}

__declspec(dllexport) void mono_profiler_init_gnmethods (const char *desc);

__declspec(dllexport) void
mono_profiler_init_gnmethods (const char *desc)
{
	/* desc: gnmethods:<dir>[,interval=SEC] */
	const char *p = desc;
	while (*p && *p != ':')
		p ++;
	if (*p)
		p ++;
	char dir [MAX_PATH];
	size_t dl = 0;
	while (p [dl] && p [dl] != ',' && dl + 1 < sizeof (dir)) {
		dir [dl] = p [dl];
		dl ++;
	}
	dir [dl] = 0;
	G.interval_ms = 60000;
	for (const char *o = p + dl; *o; ++o) {
		static const char key [] = ",interval=";
		size_t k = 0;
		while (key [k] && o [k] == key [k])
			k ++;
		if (!key [k]) {
			uint32_t v = 0;
			for (const char *d = o + k; *d >= '0' && *d <= '9'; ++d)
				v = v * 10 + (uint32_t)(*d - '0');
			if (v)
				G.interval_ms = v * 1000;
		}
	}
	while (dl && (dir [dl - 1] == '\\' || dir [dl - 1] == '/'))
		dir [-- dl] = 0;
	if (!dl) {
		dir [0] = '.';
		dir [1] = 0;
		dl = 1;
	}
	/* create the output directory and its parents */
	for (size_t i = dl > 3 ? 3 : 0; i < dl; ++i)
		if (dir [i] == '\\' || dir [i] == '/') {
			char c = dir [i];
			dir [i] = 0;
			CreateDirectoryA (dir, NULL);
			dir [i] = c;
		}
	CreateDirectoryA (dir, NULL);

	/* <exe>.<FILETIME>.gnm: process executable basename, process start time */
	char exe [MAX_PATH];
	DWORD el = GetModuleFileNameA (NULL, exe, MAX_PATH);
	exe [el < MAX_PATH ? el : MAX_PATH - 1] = 0;
	const char *base = exe;
	for (const char *s = exe; *s; ++s)
		if (*s == '\\' || *s == '/')
			base = s + 1;
	FILETIME c, e, k, u;
	GetProcessTimes (GetCurrentProcess (), &c, &e, &k, &u);
	size_t pos = 0;
	str_add (G.name, sizeof (G.name), &pos, dir);
	str_add (G.name, sizeof (G.name), &pos, "/");
	str_add (G.name, sizeof (G.name), &pos, base);
	str_add (G.name, sizeof (G.name), &pos, ".");
	u64_add (G.name, sizeof (G.name), &pos, ((uint64_t)c.dwHighDateTime << 32) | c.dwLowDateTime, 10);
	str_add (G.name, sizeof (G.name), &pos, ".gnm");

	InitializeSRWLock (&G.lock);
	InitializeSRWLock (&G.write_lock);
	G.paths = VirtualAlloc (NULL, PATHS_BYTES, MEM_RESERVE, PAGE_NOACCESS);
	G.entries = VirtualAlloc (NULL, (SIZE_T)MAX_ENTRIES * sizeof (Entry), MEM_RESERVE, PAGE_NOACCESS);
	if (!G.paths || !G.entries) {
		note ("could not reserve memory; not recording", "", 0);
		return;
	}
	note ("capturing compiled managed methods to ", G.name, 0);
	setup_instances ();

	MonoProfilerHandle h = mono_profiler_create ((MonoProfiler *)&G);
	mono_profiler_set_runtime_initialized_callback (h, runtime_initialized);
	mono_profiler_set_runtime_shutdown_end_callback (h, shutdown_end);
	mono_profiler_set_jit_done_callback (h, jit_done);
}
