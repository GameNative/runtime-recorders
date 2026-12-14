/* Host test of ginst.c: descriptions from a mock runtime, a record from them, decoded again. */
#include "../ginst.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct MClass MClass;
typedef struct {
	int kind;
	MClass *klass;
} MType;
typedef struct {
	int32_t id;
	uint32_t bits;
	void *argv [4];
} MInst;
struct MClass {
	MType type;
	int image;
	uint32_t token;
	MClass *def, *elem;
	uint32_t argc;
	MClass *args [4];
	int rank;
	GiGenericContext ctx;
	MInst inst;
};
typedef struct {
	MClass *klass;
	uint32_t token;
	GiGenericContext ctx;
	MInst minst;
	int inflated;
} MMethod;

static void *m_class (void *m) { return ((MMethod *)m)->klass; }
static uint32_t m_token (void *m) { return ((MMethod *)m)->token; }
static GiGenericContext *m_context (void *m) { return ((MMethod *)m)->inflated ? &((MMethod *)m)->ctx : NULL; }
static GiGenericContext *c_context (void *k) { return ((MClass *)k)->argc ? &((MClass *)k)->ctx : NULL; }
static void *c_image (void *k) { return (void *)(intptr_t)(((MClass *)k)->image + 1); }
static uint32_t c_token (void *k) { return ((MClass *)k)->token; }
static void *c_type (void *k) { return &((MClass *)k)->type; }
static int t_type (void *t) { return ((MType *)t)->kind; }
static void *t_class (void *t) { return ((MType *)t)->klass; }
static void *c_elem (void *k) { return ((MClass *)k)->elem; }
static int c_rank (void *k) { return ((MClass *)k)->rank; }
static void *t_ptr (void *t) { return &((MType *)t)->klass->elem->type; }
static uint32_t u_count (void *k) { return ((MClass *)k)->argc; }
static void *u_at (void *k, uint32_t i) { return i < ((MClass *)k)->argc ? ((MClass *)k)->args [i] : NULL; }
static void *u_def (void *k) { return ((MClass *)k)->def; }
static int img_index (void *image) { return (int)(intptr_t)image - 1; }
static int runtime_known (void) { return 1; }
static MClass *gtd_mark;
static int c_is_gtd (void *k) { return k == (void *)gtd_mark; }
static void nop (void) {}

static const GiApi api = {
	m_class, m_token, m_context, c_context, c_image, c_token, c_type, t_type, t_class, c_elem, c_rank, t_ptr,
	u_count, u_at, u_def, img_index, runtime_known, c_is_gtd
};

static GiSet *
new_set (uint32_t max)
{
	GiSet *set = calloc (1, sizeof (GiSet));
	set->max = max;
	set->nslots = 2;
	while (set->nslots < 2 * max)
		set->nslots *= 2;
	set->slots = calloc (set->nslots, sizeof (uint32_t));
	set->entries = calloc (max, sizeof (GiEntry));
	set->bytes_max = (uint64_t)max * 64;
	set->bytes = malloc (set->bytes_max);
	return set;
}

static double
now_ns (void)
{
	struct timespec t;
	clock_gettime (CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e9 + t.tv_nsec;
}

static MClass *
mk (MClass *c, int kind, int image, uint32_t token)
{
	memset (c, 0, sizeof (*c));
	c->type.kind = kind;
	c->type.klass = c;
	c->image = image;
	c->token = token;
	return c;
}

static MClass *
mk_ginst (MClass *c, MClass *def, uint32_t argc, MClass **args)
{
	mk (c, 0x15, def->image, def->token);
	c->def = def;
	c->argc = argc;
	c->inst.bits = argc;
	for (uint32_t i = 0; i < argc; ++i) {
		c->args [i] = args [i];
		c->inst.argv [i] = &args [i]->type;
	}
	c->ctx.class_inst = (GiGenericInst *)&c->inst;
	return c;
}

static void
mk_method (MMethod *m, MClass *klass, uint32_t token, uint32_t margc, MClass **margs)
{
	memset (m, 0, sizeof (*m));
	m->klass = klass;
	m->token = token;
	m->inflated = 1;
	m->ctx.class_inst = klass->argc ? klass->ctx.class_inst : NULL;
	if (margc) {
		m->minst.bits = margc;
		for (uint32_t i = 0; i < margc; ++i)
			m->minst.argv [i] = &margs [i]->type;
		m->ctx.method_inst = (GiGenericInst *)&m->minst;
	}
}

/* ---- decoder: canonical strings, as the server writes them ---- */
typedef struct { const uint8_t *p; uint32_t n, at; int bad; } R;
static uint32_t rv (R *r) {
	uint32_t v = 0;
	for (int i = 0; i < 5; ++i) {
		if (r->at >= r->n) { r->bad = 1; return 0; }
		uint8_t b = r->p [r->at ++];
		v |= (uint32_t)(b & 0x7f) << (7 * i);
		if (!(b & 0x80)) return v;
	}
	r->bad = 1;
	return 0;
}
static const char *prim (int k) {
	switch (k) {
	case 0x02: return "bool"; case 0x03: return "char"; case 0x04: return "i1"; case 0x05: return "u1";
	case 0x06: return "i2"; case 0x07: return "u2"; case 0x08: return "i4"; case 0x09: return "u4";
	case 0x0a: return "i8"; case 0x0b: return "u8"; case 0x0c: return "r4"; case 0x0d: return "r8";
	case 0x0e: return "string"; case 0x16: return "typedref"; case 0x18: return "i"; case 0x19: return "u";
	case 0x1c: return "object"; default: return NULL;
	}
}

static int
decode (const uint8_t *rec, uint32_t len, char out [][160], int max)
{
	static char types [64][160];
	uint64_t ids [16];
	if (len < 20 || len % 12 || rec [8] != 0xdc || rec [12] != 8 || rec [13] != 2)
		return -1;
	uint32_t payload = rec [16] | rec [17] << 8 | rec [18] << 16 | (uint32_t)rec [19] << 24;
	if (payload + 20 != len)
		return -1;
	R r = { rec + 20, payload, 0, 0 };
	uint32_t na = rv (&r);
	if (na > 16) return -1;
	for (uint32_t i = 0; i < na; ++i) {
		ids [i] = 0;
		for (int b = 0; b < 8; ++b) ids [i] |= (uint64_t)r.p [r.at ++] << (8 * b);
	}
	uint32_t nt = rv (&r);
	if (nt > 64) return -1;
	for (uint32_t t = 0; t < nt; ++t) {
		int k = r.p [r.at ++];
		char *s = types [t];
		if (prim (k)) snprintf (s, 160, "%s", prim (k));
		else if (k == 0x11 || k == 0x12) { uint32_t a = rv (&r), row = rv (&r); snprintf (s, 160, "%c:%016llx:%08x", k == 0x11 ? 'v' : 'c', (unsigned long long)ids [a], 0x02000000 | row); }
		else if (k == 0x15) {
			uint32_t d = rv (&r), argc = rv (&r);
			int p = snprintf (s, 160, "%s<", types [d]);
			for (uint32_t i = 0; i < argc; ++i) p += snprintf (s + p, 160 - p, "%s%s", i ? "," : "", types [rv (&r)]);
			snprintf (s + p, 160 - p, ">");
		} else if (k == 0x1d) snprintf (s, 160, "%s[]", types [rv (&r)]);
		else if (k == 0x0f) snprintf (s, 160, "%s*", types [rv (&r)]);
		else if (k == 0x14) { uint32_t e = rv (&r), rank = rv (&r); int p = snprintf (s, 160, "%s[", types [e]); if (rank == 1) p += snprintf (s + p, 160 - p, "*"); for (uint32_t i = 1; i < rank; ++i) p += snprintf (s + p, 160 - p, ","); snprintf (s + p, 160 - p, "]"); }
		else if (k == 0x13 || k == 0x1e) snprintf (s, 160, "%s%u", k == 0x13 ? "!" : "!!", rv (&r));
		else return -1;
	}
	uint32_t ni = rv (&r);
	if ((int)ni > max) return -1;
	for (uint32_t i = 0; i < ni; ++i) {
		uint32_t a = rv (&r), row = rv (&r);
		int p = snprintf (out [i], 160, "%016llx:%08x|", (unsigned long long)ids [a], 0x06000000 | row);
		for (int part = 0; part < 2; ++part) {
			uint32_t argc = rv (&r);
			for (uint32_t j = 0; j < argc; ++j) p += snprintf (out [i] + p, 160 - p, "%s%s", j ? "," : "", types [rv (&r)]);
			if (!part) p += snprintf (out [i] + p, 160 - p, "|");
		}
	}
	for (uint32_t i = r.at; i < payload; ++i)
		if (r.p [i]) return -1;
	return r.bad || payload - r.at >= 12 ? -1 : (int)ni;
}

static const uint64_t image_ids [3] = { 0x1111111111111111ull, 0x2222222222222222ull, 0x3333333333333333ull };
static uint64_t image_id (uint32_t i) { return image_ids [i]; }
static GiWriter w;
static uint8_t rec [GI_RECORD_BYTES];

#define CHECK(c) do { if (!(c)) { printf ("FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)

int
main (void)
{
	MClass i4, str, obj, foo, dict, list, list_def_t, list_i4arr, i4arr, i4arr2, dict_s_l, fooptr, enumerable, gparam;
	mk (&i4, 0x08, 0, 0x02000010);
	mk (&str, 0x0e, 0, 0x02000011);
	mk (&obj, 0x1c, 0, 0x02000001);
	mk (&foo, 0x11, 1, 0x02000005);                 /* a value type of image 1 */
	mk (&dict, 0x12, 0, 0x02000020);                /* Dictionary`2 */
	mk (&list, 0x12, 0, 0x02000021);                /* List`1 */
	mk (&enumerable, 0x12, 2, 0x02000030);
	mk (&i4arr, 0x1d, 0, 0x02000002); i4arr.elem = &i4;
	mk (&i4arr2, 0x14, 0, 0x02000002); i4arr2.elem = &i4; i4arr2.rank = 2;
	mk (&fooptr, 0x0f, 1, 0); fooptr.elem = &foo;
	mk (&gparam, 0x13, 0, 0);
	MClass *a1 [] = { &i4arr }, *a2 [] = { &str, &list_i4arr }, *a3 [] = { &gparam };
	mk_ginst (&list_i4arr, &list, 1, a1);
	mk_ginst (&dict_s_l, &dict, 2, a2);
	mk_ginst (&list_def_t, &list, 1, a3);

	MMethod m1, m2, m3, m4, plain;
	mk_method (&m1, &dict_s_l, 0x06000100, 0, NULL);                 /* Dictionary<string, List<int[]>>.TryGetValue */
	MClass *ma [] = { &foo, &fooptr, &i4arr2 };
	mk_method (&m2, &enumerable, 0x06000200, 3, ma);                  /* Enumerable.M<Foo, Foo*, int[,]> */
	mk_method (&m3, &list_def_t, 0x06000101, 0, NULL);               /* List<T>.Add, the shared form */
	MClass *mo [] = { &obj };
	mk_method (&m4, &list_i4arr, 0x06000102, 1, mo);                 /* List<int[]>.ConvertAll<object> */
	memset (&plain, 0, sizeof (plain));
	plain.klass = &enumerable;
	plain.token = 0x06000300;

	CHECK (gi_api_complete (&api));
	CHECK (gi_layout_check (&api, &plain) == -1);
	CHECK (gi_layout_check (&api, &m2) == -1);
	CHECK (gi_layout_check (&api, &m1) == 1);

	uint8_t d [5][GI_MAX_DESC];
	int n [5];
	CHECK (gi_describe (&api, &plain, 1, d [0], GI_MAX_DESC) == GI_NOT_GENERIC);
	CHECK (gi_describe (&api, &m2, 0, d [0], GI_MAX_DESC) == GI_SKIP_LAYOUT);
	CHECK ((n [0] = gi_describe (&api, &m1, 1, d [0], GI_MAX_DESC)) > 0);
	CHECK ((n [1] = gi_describe (&api, &m2, 1, d [1], GI_MAX_DESC)) > 0);
	CHECK ((n [2] = gi_describe (&api, &m3, 1, d [2], GI_MAX_DESC)) > 0);
	CHECK ((n [3] = gi_describe (&api, &m4, 1, d [3], GI_MAX_DESC)) > 0);
	CHECK (gi_describe (&api, &m1, 1, d [4], 6) == GI_SKIP_SIZE);

	/* a type parameter below the top level is an open type: not recorded */
	MClass list_list_t, *a4 [] = { &list_def_t };
	mk_ginst (&list_list_t, &list, 1, a4);
	MMethod m5;
	mk_method (&m5, &list_list_t, 0x06000101, 0, NULL);
	CHECK (gi_describe (&api, &m5, 1, d [4], GI_MAX_DESC) == GI_SKIP_TYPE);

	/* the runtime's form of that open type: the argument's class is the definition itself (List<List`1>, Silksong
	 * 2026-12-14: written as a plain named type, the compiler crashed on it); not recorded */
	MClass list_gtd, *a5 [] = { &list };
	mk_ginst (&list_gtd, &list, 1, a5);
	MMethod m6;
	mk_method (&m6, &list_gtd, 0x06000101, 0, NULL);
	gtd_mark = &list;
	CHECK (gi_describe (&api, &m6, 1, d [4], GI_MAX_DESC) == GI_SKIP_TYPE);
	/* the definition of an instance is still described (List`1 in List<int[]>) */
	CHECK (gi_describe (&api, &m4, 1, d [4], GI_MAX_DESC) == n [3] && !memcmp (d [4], d [3], n [3]));
	gtd_mark = NULL;

	/* a context whose instantiation does not match the exported functions turns the method arguments off */
	MMethod bad = m1;
	MInst other = { 0, 2, { &str.type, &i4.type } };
	bad.ctx.class_inst = (GiGenericInst *)&other;
	CHECK (gi_layout_check (&api, &bad) == 0);
	dict_s_l.inst.bits = 3;
	CHECK (gi_layout_check (&api, &m1) == 0);
	dict_s_l.inst.bits = 2;

	gi_writer_reset (&w);
	for (int i = 0; i < 4; ++i)
		CHECK (gi_writer_add (&w, d [i], (uint32_t)n [i]));
	uint32_t len = gi_writer_finish (&w, image_id, rec);
	CHECK (len % 12 == 0);
	char got [8][160];
	CHECK (decode (rec, len, got, 8) == 4);
	static const char *want [4] = {
		"1111111111111111:06000100|string,c:1111111111111111:02000021<i4[]>|",
		"3333333333333333:06000200||v:2222222222222222:02000005,v:2222222222222222:02000005*,i4[,]",
		"1111111111111111:06000101|!0|",
		"1111111111111111:06000102|i4[]|object",
	};
	for (int i = 0; i < 4; ++i) {
		if (strcmp (got [i], want [i])) {
			printf ("FAIL instance %d: %s\n", i, got [i]);
			return 1;
		}
	}
	/* record bytes, the test vector the server's tests decode */
	printf ("ginst_test record (%u bytes):", len);
	for (uint32_t i = 0; i < len; ++i)
		printf ("%s%02x", i % 24 ? "" : "\n  ", rec [i]);
	printf ("\n");

	/* gi_record: the jit_done work; a method without a generic context, dedupe, a full table turns recording off */
	{
		GiSet *set = new_set (3);
		volatile int32_t state = GI_STATE_UNKNOWN;
		CHECK (gi_record (&api, set, &state, &plain, nop, nop) == GI_NOT_GENERIC && state == GI_STATE_UNKNOWN);
		CHECK (gi_record (&api, set, &state, &m2, nop, nop) == GI_SKIP_LAYOUT);
		CHECK (gi_record (&api, set, &state, &m1, nop, nop) == 1 && state == GI_STATE_OK);
		CHECK (gi_record (&api, set, &state, &m1, nop, nop) == 0);
		CHECK (gi_record (&api, set, &state, &m2, nop, nop) == 1);
		CHECK (gi_record (&api, set, &state, &m3, nop, nop) == 1 && set->n == 3);
		CHECK (gi_record (&api, set, &state, &m4, nop, nop) == GI_FULL && state == GI_STATE_OFF);
		CHECK (gi_record (&api, set, &state, &m1, nop, nop) == GI_OFF && set->n == 3);
		volatile int32_t bad_state = GI_STATE_UNKNOWN;
		CHECK (gi_record (&api, set, &bad_state, &bad, nop, nop) == GI_OFF && bad_state == GI_STATE_OFF);
	}

	/* cost per jit_done of the added work (mock runtime calls: field reads, like the real accessors) */
	{
		enum { N = 20000000, G = 1000000 };
		GiSet *set = new_set (G + 16);
		volatile int32_t state = GI_STATE_UNKNOWN;
		gi_record (&api, set, &state, &m1, nop, nop);
		double t0 = now_ns ();
		for (int i = 0; i < N; ++i)
			gi_record (&api, set, &state, &plain, nop, nop);
		double plain_ns = (now_ns () - t0) / N;
		t0 = now_ns ();
		for (int i = 0; i < G; ++i) {
			m1.token = 0x06000000 | (uint32_t)(i + 0x10000);
			gi_record (&api, set, &state, &m1, nop, nop);
		}
		double new_ns = (now_ns () - t0) / G;
		t0 = now_ns ();
		for (int i = 0; i < G; ++i) {
			m1.token = 0x06000000 | (uint32_t)(i + 0x10000);
			gi_record (&api, set, &state, &m1, nop, nop);
		}
		double seen_ns = (now_ns () - t0) / G;
		m1.token = 0x06000100;
		CHECK (set->n == G + 1);
		printf ("ginst_test cost per jit_done: not generic %.1f ns, generic instance (2 class args, nested List<int[]>) "
			"new %.1f ns, already recorded %.1f ns; %.1f description bytes per instance\n",
			plain_ns, new_ns, seen_ns, (double)set->used / set->n);
	}

	/* many instances: several records, each within its limits */
	gi_writer_reset (&w);
	int records = 0, total = 0;
	for (int i = 1; i <= 5000; ++i) {
		uint8_t one [16];
		int k = 0;
		one [k++] = 0; one [k++] = 0x80 | (i & 0x7f); one [k++] = (uint8_t)(i >> 7); one [k++] = 1;
		one [k++] = 0x12; one [k++] = 1; one [k++] = 0x80 | (i & 0x7f); one [k++] = (uint8_t)(i >> 7) | 0; one [k++] = 0;
		if (!gi_writer_add (&w, one, (uint32_t)k)) {
			len = gi_writer_finish (&w, image_id, rec);
			CHECK (len && len % 12 == 0 && len <= GI_RECORD_BYTES);
			total += w.ninst;
			records ++;
			gi_writer_reset (&w);
			CHECK (gi_writer_add (&w, one, (uint32_t)k));
		}
	}
	total += w.ninst;
	records ++;
	CHECK (total == 5000 && records == 3);
	printf ("ginst_test OK\n");
	return 0;
}
