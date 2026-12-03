/*
 * mono-profiler-gnmethods.dll: Mono profiler (Windows x64) that lists the managed methods the runtime
 * JIT-compiled and writes them to a local file.
 *   MONO_PROFILE=gnmethods:<output dir>[,interval=SEC]
 * Output: <output dir>/<exe>.<FILETIME>.gnm, one record per assembly and one record (assembly id,
 * MethodDef token, score 1) per compiled method. Generic instances share their definition's token.
 * Work in the runtime is one jit_done callback per compiled method; the file is written by a separate
 * thread every interval (default 60 s) and at runtime shutdown, to <name>.gnm.tmp and then renamed.
 * Only exported Mono embedding API functions are called (declared below).
 * Licensed under the MIT license.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stdint.h>

typedef uint8_t guint8;
typedef uint32_t guint32;
typedef uint64_t guint64;

typedef struct _MonoProfiler MonoProfiler;
typedef struct _MonoProfilerDesc *MonoProfilerHandle;
typedef struct _MonoMethod MonoMethod;
typedef struct _MonoClass MonoClass;
typedef struct _MonoImage MonoImage;
typedef struct _MonoDomain MonoDomain;
typedef struct _MonoThread MonoThread;
typedef struct _MonoJitInfo MonoJitInfo;

#define MONO_API_IMPORT __declspec(dllimport)
MONO_API_IMPORT MonoProfilerHandle mono_profiler_create (MonoProfiler *prof);
MONO_API_IMPORT void mono_profiler_set_runtime_initialized_callback (MonoProfilerHandle h, void (*cb) (MonoProfiler *));
MONO_API_IMPORT void mono_profiler_set_runtime_shutdown_end_callback (MonoProfilerHandle h, void (*cb) (MonoProfiler *));
MONO_API_IMPORT void mono_profiler_set_jit_done_callback (MonoProfilerHandle h, void (*cb) (MonoProfiler *, MonoMethod *, MonoJitInfo *));
MONO_API_IMPORT MonoDomain *mono_get_root_domain (void);
MONO_API_IMPORT MonoThread *mono_thread_attach (MonoDomain *domain);
MONO_API_IMPORT void mono_thread_detach (MonoThread *thread);
MONO_API_IMPORT MonoClass *mono_method_get_class (MonoMethod *method);
MONO_API_IMPORT guint32 mono_method_get_token (MonoMethod *method);
MONO_API_IMPORT MonoImage *mono_class_get_image (MonoClass *klass);
MONO_API_IMPORT const char *mono_image_get_guid (MonoImage *image);
MONO_API_IMPORT const char *mono_image_get_filename (MonoImage *image);

struct _MonoProfiler {
	char *outdir, *name, *tmp;
	int interval;
	volatile int stopped;
	CRITICAL_SECTION mutex, write_mutex;
	MonoMethod **methods;       /* every jit_done method, in order (duplicates folded at write time) */
	size_t nmethods, cap;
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
	OutputDebugStringA (buf); /* one call: Wine's debug channel shows only the first string of a sequence */
}

/* assembly id: first 8 bytes of the MVID in GUID byte order, little-endian u64 */
static int
assembly_id (MonoImage *image, guint64 *id)
{
	const char *g = mono_image_get_guid (image);
	unsigned int d1, d2, d3;
	if (!g || sscanf (g, "%8x-%4x-%4x", &d1, &d2, &d3) != 3)
		return 0;
	/* GUID byte order: Data1, Data2, Data3 little endian -> bytes 0..7 = d1 | d2 << 32 | d3 << 48 */
	*id = (guint64)d1 | ((guint64)d2 << 32) | ((guint64)d3 << 48);
	if (*id == UINT64_MAX)
		*id = UINT64_MAX - 1;
	return 1;
}

typedef struct { guint8 *data; size_t len, cap; } Buf;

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
put_entry (Buf *b, guint32 offset)
{
	guint64 f = UINT64_MAX;
	put (b, &f, 8);
	put (b, &offset, 4);
}

typedef struct { guint64 id; MonoImage *image; } Asm;
typedef struct { guint64 id; guint32 token; } Rec;

static int
cmp_rec (const void *a, const void *b)
{
	const Rec *x = a, *y = b;
	if (x->id != y->id)
		return x->id < y->id ? -1 : 1;
	return x->token < y->token ? -1 : x->token > y->token;
}

static void
map_write (const char *why)
{
	EnterCriticalSection (&P.write_mutex);
	EnterCriticalSection (&P.mutex);
	size_t n = P.nmethods;
	MonoMethod **snap = malloc ((n ? n : 1) * sizeof (MonoMethod *));
	memcpy (snap, P.methods, n * sizeof (MonoMethod *));
	LeaveCriticalSection (&P.mutex);

	Asm *asms = NULL;           /* few hundred at most: linear search */
	size_t nasms = 0;
	Rec *recs = malloc ((n ? n : 1) * sizeof (Rec));
	size_t nrecs = 0;
	for (size_t i = 0; i < n; ++i) {
		guint32 token = mono_method_get_token (snap [i]);
		if ((token >> 24) != 0x06)
			continue; /* wrappers */
		MonoImage *image = mono_class_get_image (mono_method_get_class (snap [i]));
		size_t a;
		for (a = 0; a < nasms && asms [a].image != image; ++a)
			;
		if (a == nasms) {
			guint64 id;
			if (!assembly_id (image, &id))
				continue;
			asms = realloc (asms, (nasms + 1) * sizeof (Asm));
			asms [nasms].id = id;
			asms [nasms].image = image;
			nasms ++;
		}
		recs [nrecs].id = asms [a].id;
		recs [nrecs].token = token;
		nrecs ++;
	}
	free (snap);
	/* one record per (assembly id, token): instances and recompiles fold into their definition */
	qsort (recs, nrecs, sizeof (Rec), cmp_rec);
	size_t nu = 0;
	for (size_t i = 0; i < nrecs; ++i)
		if (!nu || recs [i].id != recs [nu - 1].id || recs [i].token != recs [nu - 1].token)
			recs [nu ++] = recs [i];

	if (nu) {
		Buf b = { 0 };
		for (size_t a = 0; a < nasms; ++a) {
			put_entry (&b, 0xffffffff);
			put (&b, &asms [a].id, 8);
			const char *path = mono_image_get_filename (asms [a].image);
			if (!path)
				path = "";
			put (&b, path, strlen (path) + 1);
			while (b.len % 4) {
				guint8 z = 0;
				put (&b, &z, 1);
			}
		}
		static const guint8 hdr [8] = { 8, 1, 0, 0, 16, 0, 0, 0 }; /* kind 8 v1, payload 16 */
		guint32 score = 1;
		for (size_t i = 0; i < nu; ++i) {
			put_entry (&b, 0xffffffdc);
			put (&b, hdr, 8);
			put (&b, &recs [i].id, 8);
			put (&b, &recs [i].token, 4);
			put (&b, &score, 4);
		}
		FILE *f = fopen (P.tmp, "wb");
		int ok = f && fwrite (b.data, 1, b.len, f) == b.len;
		if (f)
			ok = (fclose (f) == 0) && ok;
		if (ok)
			ok = MoveFileExA (P.tmp, P.name, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
		if (ok)
			logmsg ("wrote %zu methods, %zu assemblies, %zu bytes to '%s' (%s)", nu, nasms, b.len, P.name, why);
		else
			logmsg ("could not write '%s' (%s): error %lu", P.name, why, (unsigned long)GetLastError ());
		free (b.data);
	}
	free (recs);
	free (asms);
	LeaveCriticalSection (&P.write_mutex);
}

static void
jit_done (MonoProfiler *prof, MonoMethod *method, MonoJitInfo *jinfo)
{
	if (P.stopped)
		return;
	EnterCriticalSection (&P.mutex);
	if (P.nmethods == P.cap) {
		size_t c = P.cap ? P.cap * 2 : 16384;
		MonoMethod **m = realloc (P.methods, c * sizeof (MonoMethod *));
		if (!m) {
			LeaveCriticalSection (&P.mutex);
			return;
		}
		P.methods = m;
		P.cap = c;
	}
	P.methods [P.nmethods ++] = method;
	LeaveCriticalSection (&P.mutex);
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
	for (;;) {
		Sleep (P.interval * 1000);
		if (P.stopped)
			break;
		/* attached only while it calls into the runtime, so GC and shutdown never wait on a sleeping thread */
		MonoThread *t = mono_thread_attach (mono_get_root_domain ());
		map_write ("interval");
		mono_thread_detach (t);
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
		opt = next ? next : NULL;
		if (opt)
			*opt = ','; /* the loop head cuts here again */
	}
	if (P.interval <= 0)
		P.interval = 60;
	P.outdir = args; /* text after the first ':' up to the first ',' */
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
	guint64 ft = ((guint64)c.dwHighDateTime << 32) | c.dwLowDateTime;
	size_t nl = strlen (P.outdir) + strlen (exe) + 40;
	P.name = malloc (nl);
	snprintf (P.name, nl, "%s/%s.%llu.gnm", P.outdir, base ? base + 1 : exe, (unsigned long long)ft);
	P.tmp = malloc (nl + 4);
	snprintf (P.tmp, nl + 4, "%s.tmp", P.name);

	InitializeCriticalSection (&P.mutex);
	InitializeCriticalSection (&P.write_mutex);
	logmsg ("capturing compiled managed methods to '%s' every %d s", P.name, P.interval);

	MonoProfilerHandle h = mono_profiler_create (&P);
	mono_profiler_set_runtime_initialized_callback (h, runtime_initialized);
	mono_profiler_set_runtime_shutdown_end_callback (h, shutdown_end);
	mono_profiler_set_jit_done_callback (h, jit_done);
}
