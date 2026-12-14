/*
 * Generic instance records (code map extension kind 8 version 2): the type arguments of each generic method
 * instance the runtime compiled. Plain C without a C runtime or Windows headers, so a host test can run it.
 *
 * Record: the 12-byte extension entry, then u8 8, u8 2, u16 0, u32 payload bytes, then the payload
 * (v = unsigned LEB128, at most 5 bytes and 32 bits):
 *   v assembly count A (>= 1), A x u64 assembly id
 *   v type count T, T x type (a type refers only to types before it):
 *     u8 element kind (ECMA-335 ELEMENT_TYPE), then by kind:
 *       0x02-0x0e, 0x16, 0x18, 0x19, 0x1c  nothing (primitive, string, typedref, native int / uint, object)
 *       0x11 value type, 0x12 class        v assembly index (< A), v TypeDef row (1..0xffffff)
 *       0x15 generic instance              v definition type index (a 0x11 or 0x12 type), v argc (1..64), argc x v type index
 *       0x1d vector, 0x0f pointer          v element type index
 *       0x14 array                         v element type index, v rank (1..32)
 *       0x13 class / 0x1e method type parameter  v number (shared code: parameter i at argument position i)
 *   v instance count N (>= 1), N x instance:
 *     v assembly index, v MethodDef row (1..0xffffff), v class argc (0..64), class argc x v type index,
 *     v method argc (0..64), method argc x v type index; at least one argument
 *   zero bytes up to the payload length: the record (12 + 8 + payload) is a multiple of 12 bytes.
 * Each record stands alone (its own assembly and type tables).
 */
#ifndef GNMETHODS_GINST_H
#define GNMETHODS_GINST_H
#include <stddef.h>
#include <stdint.h>

#define GI_VERSION 2
#define GI_MAX_ARGS 64
#define GI_MAX_RANK 32
#define GI_MAX_DEPTH 8          /* nesting of type arguments */
#define GI_MAX_DESC 512         /* bytes of one instance description */
#define GI_RECORD_MAX_INSTANCES 2048
#define GI_RECORD_MAX_TYPES 8192
#define GI_RECORD_MAX_ASSEMBLIES 1024
#define GI_RECORD_MAX_PAYLOAD 61440
#define GI_RECORD_BYTES (12 + 8 + GI_RECORD_MAX_PAYLOAD + 12)

enum {
	GI_PTR = 0x0f, GI_VALUETYPE = 0x11, GI_CLASS = 0x12, GI_VAR = 0x13, GI_ARRAY = 0x14, GI_GENERICINST = 0x15,
	GI_TYPEDBYREF = 0x16, GI_I = 0x18, GI_U = 0x19, GI_OBJECT = 0x1c, GI_SZARRAY = 0x1d, GI_MVAR = 0x1e
};

/* MonoGenericInst / MonoGenericContext (class-internals.h, MONO_SMALL_CONFIG off): no exported accessor for a
 * method's type arguments, so they are read from these, after gi_layout_check agreed with the exported API. */
typedef struct {
	int32_t id;
	uint32_t bits;          /* type_argc : 22, is_open : 1 */
	void *type_argv [1];
} GiGenericInst;
typedef struct {
	GiGenericInst *class_inst;
	GiGenericInst *method_inst;
} GiGenericContext;

/* Runtime functions the description uses (all exported by Unity's runtime); unity_* may be missing (NULL). */
typedef struct {
	void *(*method_get_class) (void *method);
	uint32_t (*method_get_token) (void *method);
	GiGenericContext *(*method_get_context) (void *method);
	GiGenericContext *(*class_get_context) (void *klass);
	void *(*class_get_image) (void *klass);
	uint32_t (*class_get_type_token) (void *klass);
	void *(*class_get_type) (void *klass);
	int (*type_get_type) (void *type);
	void *(*class_from_mono_type) (void *type);
	void *(*class_get_element_class) (void *klass);
	int (*class_get_rank) (void *klass);
	void *(*type_get_ptr_type) (void *type);
	uint32_t (*unity_generic_argument_count) (void *klass);
	void *(*unity_generic_argument_at) (void *klass, uint32_t index);
	void *(*unity_generic_type_definition) (void *klass);
	/* the recorder's index of a file-backed image, or -1 */
	int (*image_index) (void *image);
	/* 1 when the runtime has the structure layout of ginst.h (asked once per generic instance until it says) */
	int (*runtime_known) (void);
	/* optional (NULL: not checked): 1 for a generic type definition (gnmethods.c: mono_metadata_get_generic_param_row).
	 * An open instance over a definition's own parameters (List<T> inside List<T>'s code) is, in the runtime, a
	 * GENERICINST whose class is the definition itself (metadata.c: canonical instance, cached_class = container):
	 * as an argument it must be skipped like a type parameter, not described as the plain named type. */
	int (*class_is_generic) (void *klass);
} GiApi;

enum { GI_NOT_GENERIC = 0, GI_SKIP_TYPE = -1, GI_SKIP_LAYOUT = -2, GI_SKIP_SIZE = -3, GI_SKIP_IMAGE = -4,
	GI_OFF = -5, GI_FULL = -6 };

/* session table of distinct descriptions: fixed capacity, memory from the caller (grow commits more of it) */
typedef struct {
	uint32_t offset, len;
} GiEntry;
typedef struct {
	uint32_t *slots;        /* nslots (power of two, >= 2 * max), entry index + 1, 0 = empty; zeroed */
	uint32_t nslots, max;
	GiEntry *entries;       /* max */
	uint8_t *bytes;         /* bytes_max */
	uint64_t bytes_max, used;
	volatile uint32_t n;    /* entries below n never change */
	/* makes entries [0, need_entries) and bytes [0, need_bytes) writable; 0 when it cannot */
	int (*grow) (void *ctx, uint32_t need_entries, uint64_t need_bytes);
	void *ctx;
} GiSet;

enum { GI_STATE_UNKNOWN = 0, GI_STATE_OK = 1, GI_STATE_OFF = -1 };

/*
 * The whole per-method work of jit_done for generic instances. A method without a generic context returns after
 * one call (mono_method_get_context). Otherwise: the runtime and layout checks (state: GI_STATE_*, turned off for
 * the session on a disagreement or when the table is full), the description (runtime calls, no lock held), then the
 * table insert between lock and unlock (no runtime calls). Returns 1 new, 0 known or not generic, or GI_SKIP_*,
 * GI_OFF (recording off), GI_FULL (the table just filled: recording off from now on).
 */
int gi_record (const GiApi *api, GiSet *set, volatile int32_t *state, void *method, void (*lock) (void), void (*unlock) (void));

/* 1 when every function the description needs is there */
int gi_api_complete (const GiApi *api);

/*
 * Layout check of the generic context and instance structures against the exported API, on a compiled method
 * of a generic class: 1 agreed, 0 disagreed, -1 cannot tell (not such a method).
 */
int gi_layout_check (const GiApi *api, void *method);

/*
 * Description of a compiled generic instance (the recorder's own form, compared byte for byte to deduplicate):
 * v image index, v MethodDef row, v class argc, class argument types, v method argc, method argument types; a type
 * is its element kind and then its fields, nested types inline, images by the recorder's index. Method type
 * arguments are read only when method_args_ok. Returns the length, GI_NOT_GENERIC, or a GI_SKIP_* reason.
 */
int gi_describe (const GiApi *api, void *method, int method_args_ok, uint8_t *out, int cap);

/* Writer state for one record: scratch tables, no allocation. */
typedef struct {
	uint32_t ninst;
	uint32_t type_off [GI_RECORD_MAX_TYPES];   /* record form of each type, in tbytes */
	uint32_t type_len [GI_RECORD_MAX_TYPES];
	uint16_t slot [GI_RECORD_MAX_TYPES * 2];   /* hash slots: type index + 1, 0 = empty */
	uint32_t ntypes;
	uint8_t tbytes [GI_RECORD_MAX_PAYLOAD];
	uint32_t tlen;
	uint32_t asm_image [GI_RECORD_MAX_ASSEMBLIES];
	uint32_t nasm;
	uint8_t ibytes [GI_RECORD_MAX_PAYLOAD];
	uint32_t ilen;
} GiWriter;

void gi_writer_reset (GiWriter *w);
/* adds one description; 0 when it does not fit (finish the record first; the writer is unchanged) */
int gi_writer_add (GiWriter *w, const uint8_t *desc, uint32_t len);
/* the whole record (entry + header + payload + padding) into out (GI_RECORD_BYTES); image_id maps the recorder's
 * image index to the assembly id. Returns its length, 0 when the writer is empty. Then reset the writer. */
uint32_t gi_writer_finish (const GiWriter *w, uint64_t (*image_id) (uint32_t image), uint8_t *out);

#endif
