/*
 * Generic instance records (code map extension kind 8 version 2): descriptions of compiled generic instances
 * and the record writer. Format: ginst.h. Plain C without a C runtime.
 * Licensed under the MIT license.
 */
#include "ginst.h"

static int
is_primitive (int kind)
{
	return (kind >= 0x02 && kind <= 0x0e) || kind == GI_TYPEDBYREF || kind == GI_I || kind == GI_U || kind == GI_OBJECT;
}

int
gi_api_complete (const GiApi *api)
{
	return api->method_get_class && api->method_get_token && api->method_get_context && api->class_get_context &&
		api->class_get_image && api->class_get_type_token && api->class_get_type && api->type_get_type &&
		api->class_from_mono_type && api->class_get_element_class && api->class_get_rank && api->type_get_ptr_type &&
		api->unity_generic_argument_count && api->unity_generic_argument_at && api->unity_generic_type_definition &&
		api->image_index && api->runtime_known;
}

int
gi_layout_check (const GiApi *api, void *method)
{
	GiGenericContext *mctx = api->method_get_context (method);
	void *klass = mctx ? api->method_get_class (method) : NULL;
	if (!klass)
		return -1;
	uint32_t argc = api->unity_generic_argument_count (klass);
	GiGenericContext *cctx = argc ? api->class_get_context (klass) : NULL;
	if (!cctx)
		return -1;
	/* the method's context and its class's context name the same (interned) class instantiation */
	GiGenericInst *inst = cctx->class_inst;
	if (!inst || mctx->class_inst != inst || (inst->bits & 0x3fffff) != argc || argc > GI_MAX_ARGS)
		return 0;
	for (uint32_t i = 0; i < argc; ++i) {
		void *arg = api->unity_generic_argument_at (klass, i);
		if (!arg || !inst->type_argv [i] || api->class_from_mono_type (inst->type_argv [i]) != arg)
			return 0;
	}
	return 1;
}

typedef struct {
	uint8_t *p;
	int n, cap;
} Out;

static int
put_byte (Out *o, uint8_t b)
{
	if (o->n >= o->cap)
		return 0;
	o->p [o->n ++] = b;
	return 1;
}

static int
put_v (Out *o, uint32_t v)
{
	do {
		uint8_t b = v & 0x7f;
		v >>= 7;
		if (!put_byte (o, v ? b | 0x80 : b))
			return 0;
	} while (v);
	return 1;
}

static int describe_class (const GiApi *api, void *klass, int depth, int top, Out *o);

/* a type argument (or element type): a generic type definition there is an open instance (ginst.h class_is_generic) */
static int
describe_arg (const GiApi *api, void *klass, int depth, int top, Out *o)
{
	if (klass && api->class_is_generic && api->class_is_generic (klass))
		return GI_SKIP_TYPE;
	return describe_class (api, klass, depth, top, o);
}

/* a type by its class; top: argument position of a top-level argument (shared code's type parameters), or -1 */
static int
describe_class (const GiApi *api, void *klass, int depth, int top, Out *o)
{
	if (!klass || depth > GI_MAX_DEPTH)
		return GI_SKIP_TYPE;
	void *type = api->class_get_type (klass);
	if (!type)
		return GI_SKIP_TYPE;
	int kind = api->type_get_type (type);
	if (is_primitive (kind))
		return put_byte (o, (uint8_t)kind) ? 1 : GI_SKIP_SIZE;
	int r;
	switch (kind) {
	case GI_CLASS:
	case GI_VALUETYPE: {
		uint32_t token = api->class_get_type_token (klass);
		if ((token >> 24) != 0x02 || !(token & 0xffffff))
			return GI_SKIP_TYPE;
		int image = api->image_index (api->class_get_image (klass));
		if (image < 0)
			return GI_SKIP_IMAGE;
		return put_byte (o, (uint8_t)kind) && put_v (o, (uint32_t)image) && put_v (o, token & 0xffffff) ? 1 : GI_SKIP_SIZE;
	}
	case GI_GENERICINST: {
		void *def = api->unity_generic_type_definition (klass);
		uint32_t argc = api->unity_generic_argument_count (klass);
		if (!def || !argc || argc > GI_MAX_ARGS)
			return GI_SKIP_TYPE;
		int kd = api->class_get_type (def) ? api->type_get_type (api->class_get_type (def)) : 0;
		if (kd != GI_CLASS && kd != GI_VALUETYPE)
			return GI_SKIP_TYPE;
		if (!put_byte (o, GI_GENERICINST))
			return GI_SKIP_SIZE;
		if ((r = describe_class (api, def, depth + 1, -1, o)) < 0)
			return r;
		if (!put_v (o, argc))
			return GI_SKIP_SIZE;
		for (uint32_t i = 0; i < argc; ++i)
			if ((r = describe_arg (api, api->unity_generic_argument_at (klass, i), depth + 1, -1, o)) < 0)
				return r;
		return 1;
	}
	case GI_SZARRAY:
	case GI_ARRAY: {
		int rank = kind == GI_ARRAY ? api->class_get_rank (klass) : 1;
		if (rank < 1 || rank > GI_MAX_RANK)
			return GI_SKIP_TYPE;
		if (!put_byte (o, (uint8_t)kind))
			return GI_SKIP_SIZE;
		if ((r = describe_arg (api, api->class_get_element_class (klass), depth + 1, -1, o)) < 0)
			return r;
		return kind == GI_SZARRAY || put_v (o, (uint32_t)rank) ? 1 : GI_SKIP_SIZE;
	}
	case GI_PTR: {
		void *pointee = api->type_get_ptr_type (type);
		if (!pointee || !put_byte (o, GI_PTR))
			return pointee ? GI_SKIP_SIZE : GI_SKIP_TYPE;
		return describe_arg (api, api->class_from_mono_type (pointee), depth + 1, -1, o);
	}
	case GI_VAR:
	case GI_MVAR:
		/* only shared code's own parameters: a top-level argument, parameter i at position i */
		if (top < 0)
			return GI_SKIP_TYPE;
		return put_byte (o, (uint8_t)kind) && put_v (o, (uint32_t)top) ? 1 : GI_SKIP_SIZE;
	default:
		return GI_SKIP_TYPE;
	}
}

int
gi_describe (const GiApi *api, void *method, int method_args_ok, uint8_t *out, int cap)
{
	GiGenericContext *ctx = api->method_get_context (method);
	if (!ctx)
		return GI_NOT_GENERIC;
	uint32_t token = api->method_get_token (method);
	void *klass = api->method_get_class (method);
	if ((token >> 24) != 0x06 || !(token & 0xffffff) || !klass)
		return GI_NOT_GENERIC;
	uint32_t cargc = api->unity_generic_argument_count (klass);
	GiGenericInst *minst = ctx->method_inst;
	uint32_t margc = 0;
	if (minst) {
		if (!method_args_ok)
			return GI_SKIP_LAYOUT;
		margc = minst->bits & 0x3fffff;
	}
	if (!cargc && !margc)
		return GI_NOT_GENERIC;
	if (cargc > GI_MAX_ARGS || margc > GI_MAX_ARGS)
		return GI_SKIP_TYPE;
	int image = api->image_index (api->class_get_image (klass));
	if (image < 0)
		return GI_SKIP_IMAGE;
	Out o = { out, 0, cap };
	if (!put_v (&o, (uint32_t)image) || !put_v (&o, token & 0xffffff) || !put_v (&o, cargc))
		return GI_SKIP_SIZE;
	int r;
	for (uint32_t i = 0; i < cargc; ++i)
		if ((r = describe_arg (api, api->unity_generic_argument_at (klass, i), 0, (int)i, &o)) < 0)
			return r;
	if (!put_v (&o, margc))
		return GI_SKIP_SIZE;
	for (uint32_t i = 0; i < margc; ++i) {
		void *t = minst->type_argv [i];
		if (!t)
			return GI_SKIP_TYPE;
		if ((r = describe_arg (api, api->class_from_mono_type (t), 0, (int)i, &o)) < 0)
			return r;
	}
	return o.n;
}

static uint32_t
hash_desc (const uint8_t *p, int n)
{
	uint32_t h = 2166136261u;
	for (int i = 0; i < n; ++i)
		h = (h ^ p [i]) * 16777619u;
	return h;
}

/* 1 added, 0 already there, -1 full; the caller holds the lock */
static int
set_add (GiSet *set, const uint8_t *d, int n, uint32_t h)
{
	/* the slot table may be committed only at the first insert */
	if (!set->n && set->grow && !set->grow (set->ctx, 0, 0))
		return -1;
	uint32_t mask = set->nslots - 1, s = h & mask;
	for (;; s = (s + 1) & mask) {
		uint32_t k = set->slots [s];
		if (!k)
			break;
		const GiEntry *e = &set->entries [k - 1];
		if (e->len == (uint32_t)n) {
			const uint8_t *b = set->bytes + e->offset;
			int i = 0;
			while (i < n && b [i] == d [i])
				i ++;
			if (i == n)
				return 0;
		}
	}
	uint32_t k = set->n;
	if (k >= set->max || set->used + (uint64_t)n > set->bytes_max ||
		(set->grow && !set->grow (set->ctx, k + 1, set->used + (uint64_t)n)))
		return -1;
	for (int i = 0; i < n; ++i)
		set->bytes [set->used + i] = d [i];
	set->entries [k].offset = (uint32_t)set->used;
	set->entries [k].len = (uint32_t)n;
	set->used += (uint64_t)n;
	set->slots [s] = k + 1;
	__atomic_store_n (&set->n, k + 1, __ATOMIC_RELEASE);
	return 1;
}

int
gi_record (const GiApi *api, GiSet *set, volatile int32_t *state, void *method, void (*lock) (void), void (*unlock) (void))
{
	if (*state == GI_STATE_OFF)
		return GI_OFF;
	/* the one test a method that is not a generic instance takes */
	if (!api->method_get_context (method))
		return GI_NOT_GENERIC;
	if (*state == GI_STATE_UNKNOWN && !api->runtime_known ()) {
		*state = GI_STATE_OFF;
		return GI_OFF;
	}
	int check = gi_layout_check (api, method);
	if (check == 0) {
		*state = GI_STATE_OFF;
		return GI_OFF;
	}
	if (check == 1 && *state == GI_STATE_UNKNOWN)
		*state = GI_STATE_OK;
	uint8_t desc [GI_MAX_DESC];
	int n = gi_describe (api, method, *state == GI_STATE_OK, desc, sizeof (desc));
	if (n <= 0)
		return n;
	uint32_t h = hash_desc (desc, n);
	lock ();
	int r = *state == GI_STATE_OFF ? -1 : set_add (set, desc, n, h);
	unlock ();
	if (r < 0) {
		int was = *state;
		*state = GI_STATE_OFF;
		return was == GI_STATE_OFF ? GI_OFF : GI_FULL;
	}
	return r;
}

/* ---- writer ---- */

typedef struct {
	const uint8_t *p;
	uint32_t n, at;
	int bad;
} In;

static uint32_t
get_v (In *in)
{
	uint32_t v = 0;
	for (int i = 0; i < 5; ++i) {
		if (in->at >= in->n) {
			in->bad = 1;
			return 0;
		}
		uint8_t b = in->p [in->at ++];
		v |= (uint32_t)(b & 0x7f) << (7 * i);
		if (!(b & 0x80))
			return v;
	}
	in->bad = 1;
	return 0;
}

static uint32_t
get_byte (In *in)
{
	if (in->at >= in->n) {
		in->bad = 1;
		return 0;
	}
	return in->p [in->at ++];
}

void
gi_writer_reset (GiWriter *w)
{
	w->ninst = 0;
	w->ntypes = 0;
	w->tlen = 0;
	w->nasm = 0;
	w->ilen = 0;
	for (uint32_t i = 0; i < GI_RECORD_MAX_TYPES * 2; ++i)
		w->slot [i] = 0;
}

static uint32_t
hash_bytes (const uint8_t *p, uint32_t n)
{
	uint32_t h = 2166136261u;
	for (uint32_t i = 0; i < n; ++i)
		h = (h ^ p [i]) * 16777619u;
	return h;
}

static int
same_bytes (const uint8_t *a, const uint8_t *b, uint32_t n)
{
	for (uint32_t i = 0; i < n; ++i)
		if (a [i] != b [i])
			return 0;
	return 1;
}

static int
asm_index (GiWriter *w, uint32_t image)
{
	for (uint32_t i = 0; i < w->nasm; ++i)
		if (w->asm_image [i] == image)
			return (int)i;
	if (w->nasm >= GI_RECORD_MAX_ASSEMBLIES)
		return -1;
	w->asm_image [w->nasm] = image;
	return (int)w->nasm ++;
}

/* the record's index of the type at in (its record form interned in the type table), or -1 */
static int
intern_type (GiWriter *w, In *in, int depth)
{
	uint8_t buf [8 + 5 * (GI_MAX_ARGS + 4)];
	Out o = { buf, 0, sizeof (buf) };
	if (depth > GI_MAX_DEPTH + 1)
		return -1;
	uint32_t kind = get_byte (in);
	put_byte (&o, (uint8_t)kind);
	if (is_primitive ((int)kind)) {
	} else if (kind == GI_CLASS || kind == GI_VALUETYPE) {
		int a = asm_index (w, get_v (in));
		uint32_t row = get_v (in);
		if (a < 0)
			return -1;
		put_v (&o, (uint32_t)a);
		put_v (&o, row);
	} else if (kind == GI_GENERICINST) {
		int def = intern_type (w, in, depth + 1);
		uint32_t argc = get_v (in);
		if (def < 0 || !argc || argc > GI_MAX_ARGS)
			return -1;
		put_v (&o, (uint32_t)def);
		put_v (&o, argc);
		for (uint32_t i = 0; i < argc; ++i) {
			int t = intern_type (w, in, depth + 1);
			if (t < 0)
				return -1;
			put_v (&o, (uint32_t)t);
		}
	} else if (kind == GI_SZARRAY || kind == GI_PTR || kind == GI_ARRAY) {
		int t = intern_type (w, in, depth + 1);
		if (t < 0)
			return -1;
		put_v (&o, (uint32_t)t);
		if (kind == GI_ARRAY)
			put_v (&o, get_v (in));
	} else if (kind == GI_VAR || kind == GI_MVAR) {
		put_v (&o, get_v (in));
	} else {
		return -1;
	}
	if (in->bad || o.n >= o.cap)
		return -1;
	uint32_t mask = GI_RECORD_MAX_TYPES * 2 - 1;
	uint32_t s = hash_bytes (buf, (uint32_t)o.n) & mask;
	for (;; s = (s + 1) & mask) {
		uint32_t t = w->slot [s];
		if (!t)
			break;
		t --;
		if (w->type_len [t] == (uint32_t)o.n && same_bytes (w->tbytes + w->type_off [t], buf, (uint32_t)o.n))
			return (int)t;
	}
	if (w->ntypes >= GI_RECORD_MAX_TYPES || w->tlen + (uint32_t)o.n > sizeof (w->tbytes))
		return -1;
	uint32_t t = w->ntypes ++;
	w->type_off [t] = w->tlen;
	w->type_len [t] = (uint32_t)o.n;
	for (int i = 0; i < o.n; ++i)
		w->tbytes [w->tlen ++] = buf [i];
	w->slot [s] = (uint16_t)(t + 1);
	return (int)t;
}

static uint32_t
v_len (uint32_t v)
{
	uint32_t n = 1;
	while (v >= 0x80) {
		v >>= 7;
		n ++;
	}
	return n;
}

static uint32_t
payload_estimate (const GiWriter *w)
{
	return v_len (w->nasm) + 8 * w->nasm + v_len (w->ntypes) + w->tlen + v_len (w->ninst) + w->ilen;
}

int
gi_writer_add (GiWriter *w, const uint8_t *desc, uint32_t len)
{
	/* room for the worst case, so a description is never half added: each byte of a description adds at most
	 * one type, one assembly and 3 bytes of record form to the type table and to the instance */
	if (!len || len > GI_MAX_DESC || w->ninst >= GI_RECORD_MAX_INSTANCES || w->ntypes + len > GI_RECORD_MAX_TYPES ||
		w->nasm + len > GI_RECORD_MAX_ASSEMBLIES || payload_estimate (w) + 14 * len + 32 > GI_RECORD_MAX_PAYLOAD)
		return 0;
	In in = { desc, len, 0, 0 };
	uint8_t buf [16 + 10 * GI_MAX_ARGS];
	Out o = { buf, 0, sizeof (buf) };
	int a = asm_index (w, get_v (&in));
	uint32_t row = get_v (&in);
	put_v (&o, (uint32_t)a);
	put_v (&o, row);
	for (int part = 0; part < 2; ++part) {
		uint32_t argc = get_v (&in);
		if (in.bad || argc > GI_MAX_ARGS)
			return 1; /* not a description: dropped */
		put_v (&o, argc);
		for (uint32_t i = 0; i < argc; ++i) {
			int t = intern_type (w, &in, 0);
			if (t < 0)
				return 1;
			put_v (&o, (uint32_t)t);
		}
	}
	if (a < 0 || in.bad || in.at != in.n || o.n >= o.cap)
		return 1;
	for (int i = 0; i < o.n; ++i)
		w->ibytes [w->ilen ++] = buf [i];
	w->ninst ++;
	return 1;
}

uint32_t
gi_writer_finish (const GiWriter *w, uint64_t (*image_id) (uint32_t image), uint8_t *out)
{
	if (!w->ninst)
		return 0;
	Out o = { out, 20, GI_RECORD_BYTES };
	put_v (&o, w->nasm);
	for (uint32_t i = 0; i < w->nasm; ++i) {
		uint64_t id = image_id (w->asm_image [i]);
		for (int b = 0; b < 8; ++b)
			put_byte (&o, (uint8_t)(id >> (8 * b)));
	}
	put_v (&o, w->ntypes);
	for (uint32_t i = 0; i < w->tlen; ++i)
		put_byte (&o, w->tbytes [i]);
	put_v (&o, w->ninst);
	for (uint32_t i = 0; i < w->ilen; ++i)
		put_byte (&o, w->ibytes [i]);
	while (o.n % 12)
		put_byte (&o, 0);
	uint32_t payload = (uint32_t)o.n - 20;
	for (int i = 0; i < 12; ++i)
		out [i] = 0xff;
	out [8] = 0xdc;
	out [12] = 8;
	out [13] = GI_VERSION;
	out [14] = 0;
	out [15] = 0;
	for (int b = 0; b < 4; ++b)
		out [16 + b] = (uint8_t)(payload >> (8 * b));
	return (uint32_t)o.n;
}
