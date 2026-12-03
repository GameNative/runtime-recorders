/*
 * mono-profiler-gnmethods.dll: Mono profiler (Windows x64) that lists the managed methods the runtime
 * JIT-compiled and writes them to a local file.
 *   MONO_PROFILE=gnmethods:<output dir>[,interval=SEC]
 * Output: <output dir>/<exe>.<FILETIME>.gnm, one record per assembly and one record (assembly id,
 * MethodDef token, score 1) per compiled method. Generic instances share their definition's token.
 * All runtime calls happen in the jit_done callback, on the compiling thread: it reads the method token
 * and, the first time an image is seen, copies the image's id and path. The writer thread (every interval,
 * default 60 s, below normal priority) and the runtime-shutdown write use only this file's own tables and
 * append what is new since the last write: load records for new images, then the new method records in
 * arrival order (duplicates possible). The writer thread never attaches to the runtime.
 * Only exported Mono embedding API functions are called (declared below).
 * Licensed under the MIT license.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stdint.h>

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

#define MAX_IMAGES 4096
#define CHUNK_RECS 16384
#define MAX_CHUNKS 4096 /* 64M records */

typedef struct {
	MonoImage *image;
	uint64_t id;
	int valid;  /* 1: file-backed with a MVID; else -(skip kind) */
	char *path; /* own copy */
} Image;

typedef struct {
	uint32_t image;
	uint32_t token;
} Entry;

struct _MonoProfiler {
	char *outdir, *name;
	int interval;
	volatile int stopped;
	CRITICAL_SECTION mutex;       /* guards the counts and table appends */
	CRITICAL_SECTION write_mutex; /* one file write at a time */
	Image images [MAX_IMAGES];    /* entries below nimages never change */
	volatile uint32_t nimages;
	Entry *chunks [MAX_CHUNKS];   /* chunks never move; entries below nentries never change */
	volatile uint32_t nentries;
	uint32_t written_images, written_entries; /* already in the file (write_mutex) */
	int failed;                               /* a write failed: stop appending */
};

static MonoProfiler P;

static void
logmsg (const char *fmt, ...)
{
	char buf [1024];
	int n = snprintf (buf, sizeof (buf), "gnmethods | ");
	va_list ap;
	va_start (ap, fmt);
	vsnprintf (buf + n, sizeof (buf) - n, fmt, ap);
	va_end (ap);
	fprintf (stderr, "%s\n", buf);
	fflush (stderr);
	OutputDebugStringA (buf);
}

/* assembly id: first 8 bytes of the MVID in GUID byte order, little-endian u64 */
static int
assembly_id (const char *g, uint64_t *id)
{
	unsigned int d1, d2, d3;
	if (!g || sscanf (g, "%8x-%4x-%4x", &d1, &d2, &d3) != 3)
		return 0;
	*id = (uint64_t)d1 | ((uint64_t)d2 << 32) | ((uint64_t)d3 << 48);
	if (*id == UINT64_MAX)
		*id = UINT64_MAX - 1;
	return 1;
}

enum { SKIP_NO_METHOD, SKIP_TOKEN, SKIP_NO_CLASS, SKIP_NO_IMAGE, SKIP_DYNAMIC, SKIP_NO_GUID, SKIP_NO_PATH, SKIP_FULL, SKIP_KINDS };
static const char *const skip_names [SKIP_KINDS] = {
	"no method", "token not a MethodDef (wrapper or dynamic method)", "no class", "no image",
	"dynamic image", "image without MVID", "image without file name", "table full"
};
static volatile LONG skip_seen [SKIP_KINDS];

/* one stderr line the first time each kind of skip happens */
static void
skip (int kind, uint32_t token)
{
	if (!InterlockedExchange (&skip_seen [kind], 1))
		logmsg ("skipping methods: %s (first token 0x%08x)", skip_names [kind], token);
}

static int
find_image (MonoImage *image, uint32_t from, uint32_t to)
{
	for (uint32_t i = from; i < to; ++i)
		if (P.images [i].image == image)
			return (int)i;
	return -1;
}

/* image index; the first sighting copies the id and path (runtime calls outside the mutex) */
static int
image_index (MonoImage *image)
{
	uint32_t n = P.nimages;
	MemoryBarrier ();
	int i = find_image (image, 0, n);
	if (i < 0) {
		Image im = { image, 0, 0, NULL };
		/* only file-backed images: a MVID and a file name */
		const char *path = NULL;
		if (mono_image_is_dynamic (image))
			im.valid = -SKIP_DYNAMIC;
		else if (!assembly_id (mono_image_get_guid (image), &im.id))
			im.valid = -SKIP_NO_GUID;
		else if (!(path = mono_image_get_filename (image)) || !path [0] || strnlen (path, 32768) >= 32768)
			im.valid = -SKIP_NO_PATH;
		else
			im.valid = 1;
		im.path = _strdup (im.valid == 1 ? path : "");
		if (!im.path)
			return -1;
		EnterCriticalSection (&P.mutex);
		i = find_image (image, n, P.nimages);
		if (i < 0 && P.nimages < MAX_IMAGES) {
			i = (int)P.nimages;
			P.images [i] = im;
			im.path = NULL;
			MemoryBarrier ();
			P.nimages = i + 1;
		}
		LeaveCriticalSection (&P.mutex);
		free (im.path);
		if (i < 0)
			return -1;
	}
	return i;
}

static void
jit_done (MonoProfiler *prof, MonoMethod *method, MonoJitInfo *jinfo)
{
	if (P.stopped)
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
	if (P.images [image].valid != 1) {
		skip (-P.images [image].valid, token);
		return;
	}
	Entry *fresh = NULL;
	for (;;) {
		EnterCriticalSection (&P.mutex);
		uint32_t n = P.nentries, c = n / CHUNK_RECS;
		if (c >= MAX_CHUNKS) {
			LeaveCriticalSection (&P.mutex);
			break;
		}
		if (!P.chunks [c] && fresh) {
			P.chunks [c] = fresh;
			fresh = NULL;
		}
		if (P.chunks [c]) {
			Entry *e = &P.chunks [c][n % CHUNK_RECS];
			e->image = (uint32_t)image;
			e->token = token;
			MemoryBarrier ();
			P.nentries = n + 1;
			LeaveCriticalSection (&P.mutex);
			break;
		}
		LeaveCriticalSection (&P.mutex);
		/* a new chunk once per CHUNK_RECS methods, allocated outside the mutex */
		fresh = malloc (CHUNK_RECS * sizeof (Entry));
		if (!fresh)
			return;
	}
	free (fresh);
}

typedef struct { uint8_t *data; size_t len, cap; } Buf;

static void
put (Buf *b, const void *p, size_t n)
{
	if (b->len + n > b->cap) {
		size_t c = b->cap ? b->cap * 2 : 65536;
		while (c < b->len + n)
			c *= 2;
		b->data = realloc (b->data, c);
		b->cap = c;
	}
	memcpy (b->data + b->len, p, n);
	b->len += n;
}

static void
put_entry (Buf *b, uint32_t offset)
{
	uint64_t f = UINT64_MAX;
	put (b, &f, 8);
	put (b, &offset, 4);
}

/* no runtime calls: appends the tail of the tables filled by jit_done */
static void
map_write (const char *why)
{
	EnterCriticalSection (&P.write_mutex);
	EnterCriticalSection (&P.mutex);
	uint32_t n = P.nentries, nimages = P.nimages;
	LeaveCriticalSection (&P.mutex);
	if (P.failed || (n == P.written_entries && nimages == P.written_images)) {
		LeaveCriticalSection (&P.write_mutex);
		return;
	}

	/* entries and images below the counts never change, so they are read without the mutex */
	Buf b = { 0 };
	for (uint32_t i = P.written_images; i < nimages; ++i) {
		Image *im = &P.images [i];
		if (im->valid != 1)
			continue;
		put_entry (&b, 0xffffffff);
		put (&b, &im->id, 8);
		put (&b, im->path, strlen (im->path) + 1);
		while (b.len % 4) {
			uint8_t z = 0;
			put (&b, &z, 1);
		}
	}
	static const uint8_t hdr [8] = { 8, 1, 0, 0, 16, 0, 0, 0 }; /* kind 8 v1, payload 16 */
	uint32_t score = 1;
	for (uint32_t i = P.written_entries; i < n; ++i) {
		Entry e = P.chunks [i / CHUNK_RECS][i % CHUNK_RECS];
		if (P.images [e.image].valid != 1)
			continue;
		put_entry (&b, 0xffffffdc);
		put (&b, hdr, 8);
		put (&b, &P.images [e.image].id, 8);
		put (&b, &e.token, 4);
		put (&b, &score, 4);
	}
	int ok = 1;
	if (b.len) {
		/* record offsets are file offsets: the file always ends on a record boundary (multiple of 4) */
		FILE *f = fopen (P.name, "ab");
		ok = f && fwrite (b.data, 1, b.len, f) == b.len;
		if (f)
			ok = (fclose (f) == 0) && ok;
	}
	if (ok) {
		logmsg ("appended %u methods, %u images, %zu bytes to '%s' (%s)", n - P.written_entries, nimages - P.written_images, b.len, P.name, why);
		P.written_entries = n;
		P.written_images = nimages;
	} else {
		P.failed = 1;
		logmsg ("could not write '%s' (%s): error %lu", P.name, why, (unsigned long)GetLastError ());
	}
	free (b.data);
	LeaveCriticalSection (&P.write_mutex);
}

static void
shutdown_end (MonoProfiler *prof)
{
	if (P.stopped)
		return;
	P.stopped = 1;
	map_write ("runtime shutdown");
}

static DWORD WINAPI
writer_thread (void *arg)
{
	SetThreadPriority (GetCurrentThread (), THREAD_PRIORITY_BELOW_NORMAL);
	for (;;) {
		Sleep (P.interval * 1000);
		if (P.stopped)
			break;
		map_write ("interval");
	}
	return 0;
}

static void
runtime_initialized (MonoProfiler *prof)
{
	if (!CreateThread (NULL, 0, writer_thread, NULL, 0, NULL))
		logmsg ("could not start the writer thread: error %lu", (unsigned long)GetLastError ());
}

__declspec(dllexport) void mono_profiler_init_gnmethods (const char *desc);

__declspec(dllexport) void
mono_profiler_init_gnmethods (const char *desc)
{
	const char *col = strchr (desc, ':');
	char *args = _strdup (col ? col + 1 : ".");
	char *opt = strchr (args, ',');
	P.interval = 60;
	while (opt) {
		*opt++ = 0;
		char *next = strchr (opt, ',');
		if (next)
			*next = 0;
		if (!strncmp (opt, "interval=", 9))
			P.interval = atoi (opt + 9);
		else
			logmsg ("ignored option '%s' (interval=SEC)", opt);
		opt = next;
		if (opt)
			*opt = ',';
	}
	if (P.interval <= 0)
		P.interval = 60;
	P.outdir = args;
	size_t l = strlen (P.outdir);
	while (l && (P.outdir [l - 1] == '\\' || P.outdir [l - 1] == '/'))
		P.outdir [--l] = 0;
	/* create the output directory and its parents */
	for (char *s = P.outdir + (l > 3 ? 3 : 0); *s; ++s)
		if (*s == '\\' || *s == '/') {
			char c = *s;
			*s = 0;
			CreateDirectoryA (P.outdir, NULL);
			*s = c;
		}
	CreateDirectoryA (P.outdir, NULL);

	/* <exe>.<FILETIME>.gnm: process executable basename, process start time */
	char exe [MAX_PATH];
	DWORD el = GetModuleFileNameA (NULL, exe, MAX_PATH);
	exe [el < MAX_PATH ? el : MAX_PATH - 1] = 0;
	char *base = strrchr (exe, '\\');
	if (!base)
		base = strrchr (exe, '/');
	FILETIME c, e, k, u;
	GetProcessTimes (GetCurrentProcess (), &c, &e, &k, &u);
	uint64_t ft = ((uint64_t)c.dwHighDateTime << 32) | c.dwLowDateTime;
	size_t nl = strlen (P.outdir) + strlen (exe) + 40;
	P.name = malloc (nl);
	snprintf (P.name, nl, "%s/%s.%llu.gnm", P.outdir, base ? base + 1 : exe, (unsigned long long)ft);

	InitializeCriticalSection (&P.mutex);
	InitializeCriticalSection (&P.write_mutex);
	P.chunks [0] = malloc (CHUNK_RECS * sizeof (Entry));
	logmsg ("capturing compiled managed methods to '%s' every %d s", P.name, P.interval);

	MonoProfilerHandle h = mono_profiler_create (&P);
	mono_profiler_set_runtime_initialized_callback (h, runtime_initialized);
	mono_profiler_set_runtime_shutdown_end_callback (h, shutdown_end);
	mono_profiler_set_jit_done_callback (h, jit_done);
}
