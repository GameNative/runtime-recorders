// gn-clr-recorder: CoreCLR profiler that lists the managed methods the runtime compiled and writes
// them to a local file.
//
// Event mask: COR_PRF_MONITOR_JIT_COMPILATION only. No enter/leave hooks, no ReJIT, no DISABLE_* flag,
// so tiered compilation, inlining and ReadyToRun code are unchanged. JITInlining always allows inlining.
//
// Score per FunctionID: 1 when compiled once; 30 when compiled again while it already had code
// (tier 0 -> tier 1, ReadyToRun -> tier 1, or OSR). Records key on (module MVID, mdMethodDef);
// instantiations of one method merge by taking the largest score.
// GN_CLR_RECORDER_SAMPLE_HZ (off by default) adds one per sample of the startup thread.
#include <windows.h>
#include <new>
#include "corhdr.h"
typedef struct ASSEMBLYMETADATA ASSEMBLYMETADATA;
#include "corprof.h"
#include "callback_stubs.h"
#include "writer.h"

// {6E1D5A9C-3B7F-4C2E-9A41-7D0B8F52C3E6}
static const GUID CLSID_Recorder = {0x6e1d5a9c, 0x3b7f, 0x4c2e, {0x9a, 0x41, 0x7d, 0x0b, 0x8f, 0x52, 0xc3, 0xe6}};
// IMetaDataImport, from dotnet/runtime src/coreclr/inc/cor.h. Only GetScopeProps (vtable slot 10) is used.
static const GUID IID_MetaDataImport = {0x7dac8207, 0xd3ae, 0x4c75, {0x9b, 0x67, 0x92, 0x80, 0x1a, 0x49, 0x7d, 0x44}};
struct IMetaDataImportMin : IUnknown {
    virtual void STDMETHODCALLTYPE CloseEnum(void *) = 0;
    virtual HRESULT STDMETHODCALLTYPE CountEnum(void *, ULONG *) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetEnum(void *, ULONG) = 0;
    virtual HRESULT STDMETHODCALLTYPE EnumTypeDefs(void **, mdTypeDef *, ULONG, ULONG *) = 0;
    virtual HRESULT STDMETHODCALLTYPE EnumInterfaceImpls(void **, mdTypeDef, mdInterfaceImpl *, ULONG, ULONG *) = 0;
    virtual HRESULT STDMETHODCALLTYPE EnumTypeRefs(void **, mdTypeRef *, ULONG, ULONG *) = 0;
    virtual HRESULT STDMETHODCALLTYPE FindTypeDefByName(LPCWSTR, mdToken, mdTypeDef *) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetScopeProps(LPWSTR, ULONG, ULONG *, GUID *) = 0;
};

static const DWORD kEventMask = COR_PRF_MONITOR_JIT_COMPILATION;
static const UINT32 kScoreCompiled = 1;
static const UINT32 kScoreRecompiled = 30;
static const UINT32 kMaxMethods = 200000;     // FunctionIDs tracked; later ones are dropped
static const UINT32 kTableSize = 1u << 18;    // open addressing, load <= 0.77
static const UINT32 kMaxModules = 4096;
static const DWORD kFlushMs = 30000;

struct FuncEntry {           // 24 bytes; fid 0 = empty
    UINT_PTR fid;
    UINT32 token;
    UINT16 module;
    UINT16 pad;
    UINT32 score;            // compile score + samples, saturating
    UINT32 pad2;
};
struct ModEntry {
    ModuleID id;
    UINT64 asmId;
    char *path;              // UTF-8, HeapAlloc; null if the module has no file
};

static FuncEntry g_funcs[kTableSize];
static ModEntry g_mods[kMaxModules];
static UINT32 g_nFuncs, g_nMods;
static CRITICAL_SECTION g_lock;
static volatile LONG g_dirty;
static ICorProfilerInfo *g_info;
static ICorProfilerInfo2 *g_info2;
static HANDLE g_stopEvent, g_flushThread, g_sampleThread, g_mainThread;
static DWORD g_sampleHz;
static volatile LONG g_active;
// Counters for GN_CLR_RECORDER_STATS.
static volatile LONG g_jitEvents, g_recompiledSeen, g_recompiledHadCode, g_dropped, g_samples, g_sampleHits;

static wchar_t g_outDir[MAX_PATH];
static wchar_t g_outFile[MAX_PATH];     // empty until the first flush sets the name
static BOOL g_outIsFile;
static wchar_t g_exeName[MAX_PATH];
static ULONGLONG g_startFiletime;

static UINT32 hashFid(UINT_PTR f) {
    UINT64 x = (UINT64)f;
    x ^= x >> 33; x *= 0xff51afd7ed558ccdull; x ^= x >> 33;
    return (UINT32)x & (kTableSize - 1);
}

// Caller holds g_lock. Returns the slot for fid, or the empty slot where it would go.
static FuncEntry *findSlot(UINT_PTR fid) {
    UINT32 i = hashFid(fid);
    while (g_funcs[i].fid && g_funcs[i].fid != fid) i = (i + 1) & (kTableSize - 1);
    return &g_funcs[i];
}

static void *heapAlloc(SIZE_T n) { return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n); }
static void heapFree(void *p) { if (p) HeapFree(GetProcessHeap(), 0, p); }

static char *toUtf8(const wchar_t *w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (n <= 0) return NULL;
    char *s = (char *)heapAlloc(n);
    if (s) WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
    return s;
}

static const wchar_t *baseName(const wchar_t *p) {
    const wchar_t *b = p;
    for (; *p; p++) if (*p == L'\\' || *p == L'/') b = p + 1;
    return b;
}

// Returns the module index, resolving MVID and path on first sight. UINT32_MAX if unusable.
static UINT32 moduleIndex(ModuleID mod) {
    EnterCriticalSection(&g_lock);
    for (UINT32 i = g_nMods; i-- > 0;) {
        if (g_mods[i].id == mod) { LeaveCriticalSection(&g_lock); return i; }
    }
    LeaveCriticalSection(&g_lock);

    UINT64 asmId = 0;
    BOOL ok = FALSE;
    IUnknown *unk = NULL;
    if (SUCCEEDED(g_info->GetModuleMetaData(mod, 0 /* ofRead */, IID_MetaDataImport, &unk)) && unk) {
        GUID mvid;
        ULONG n = 0;
        if (SUCCEEDED(((IMetaDataImportMin *)unk)->GetScopeProps(NULL, 0, &n, &mvid))) {
            asmId = gn_assembly_id((const uint8_t *)&mvid);
            ok = TRUE;
        }
        unk->Release();
    }
    wchar_t path[MAX_PATH * 2];
    ULONG len = 0;
    LPCBYTE base = NULL;
    AssemblyID assembly = 0;
    path[0] = 0;
    if (FAILED(g_info->GetModuleInfo(mod, &base, MAX_PATH * 2, &len, path, &assembly))) path[0] = 0;
    path[MAX_PATH * 2 - 1] = 0;
    if (!ok || !path[0]) return UINT32_MAX;   // dynamic or in-memory module

    EnterCriticalSection(&g_lock);
    UINT32 idx = UINT32_MAX;
    for (UINT32 i = 0; i < g_nMods; i++) if (g_mods[i].id == mod) idx = i;
    if (idx == UINT32_MAX && g_nMods < kMaxModules) {
        idx = g_nMods++;
        g_mods[idx].id = mod;
        g_mods[idx].asmId = asmId;
        g_mods[idx].path = toUtf8(path);
    }
    LeaveCriticalSection(&g_lock);
    return idx;
}

// Adds score to fid (creating it), or keeps the larger value when isMax. Drops new fids when full.
static void addScore(UINT_PTR fid, UINT32 module, UINT32 token, UINT32 score, BOOL isMax) {
    EnterCriticalSection(&g_lock);
    FuncEntry *e = findSlot(fid);
    if (!e->fid) {
        if (g_nFuncs >= kMaxMethods) { LeaveCriticalSection(&g_lock); InterlockedIncrement(&g_dropped); return; }
        e->fid = fid; e->token = token; e->module = (UINT16)module; e->score = 0;
        g_nFuncs++;
    }
    UINT64 s = isMax ? (e->score > score ? e->score : score) : (UINT64)e->score + score;
    e->score = s > 0xffffffffu ? 0xffffffffu : (UINT32)s;
    LeaveCriticalSection(&g_lock);
    g_dirty = 1;
}

static BOOL lookupFid(UINT_PTR fid) {
    EnterCriticalSection(&g_lock);
    BOOL found = findSlot(fid)->fid != 0;
    LeaveCriticalSection(&g_lock);
    return found;
}

static void recordFunction(FunctionID fid, UINT32 score, BOOL isMax) {
    ClassID cls; ModuleID mod; mdToken tok;
    if (FAILED(g_info->GetFunctionInfo(fid, &cls, &mod, &tok))) return;
    if ((tok & 0xff000000u) != 0x06000000u) return;
    UINT32 m = moduleIndex(mod);
    if (m == UINT32_MAX) return;
    addScore(fid, m, tok, score, isMax);
}

// ---- output ------------------------------------------------------------------------------------

static int cmpMethod(const void *a, const void *b) {
    const GnMethod *x = (const GnMethod *)a, *y = (const GnMethod *)b;
    if (x->assembly != y->assembly) return x->assembly < y->assembly ? -1 : 1;
    if (x->token != y->token) return x->token < y->token ? -1 : 1;
    return 0;
}

static void appendW(wchar_t *dst, const wchar_t *src) { lstrcatW(dst, src); }

static void u64ToDec(UINT64 v, wchar_t *out) {
    wchar_t tmp[24]; int n = 0;
    do { tmp[n++] = (wchar_t)(L'0' + v % 10); v /= 10; } while (v);
    for (int i = 0; i < n; i++) out[i] = tmp[n - 1 - i];
    out[n] = 0;
}

static void writeFileAtomic(const wchar_t *final, const void *data, DWORD size) {
    wchar_t tmp[MAX_PATH + 8];
    lstrcpynW(tmp, final, MAX_PATH);
    appendW(tmp, L".tmp");
    HANDLE h = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD wrote = 0;
    BOOL ok = WriteFile(h, data, size, &wrote, NULL) && wrote == size;
    CloseHandle(h);
    if (ok) ok = MoveFileExW(tmp, final, MOVEFILE_REPLACE_EXISTING);
    if (!ok) DeleteFileW(tmp);
}

static char *putStat(char *p, const char *name, UINT64 v) {
    while (*name) *p++ = *name++;
    *p++ = '=';
    char tmp[24]; int n = 0;
    do { tmp[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n) *p++ = tmp[--n];
    *p++ = '\n';
    return p;
}

// Opt-in (GN_CLR_RECORDER_STATS=1) counters, written to <output file>.log.
// functions - records = FunctionIDs merged into one (MVID, token) record (generic instantiations).
static void writeStats(UINT32 functions, UINT32 records, UINT32 recompiled) {
    if (!g_outFile[0]) return;
    wchar_t path[MAX_PATH + 8];
    lstrcpynW(path, g_outFile, MAX_PATH);
    appendW(path, L".log");
    char buf[512], *p = buf;
    p = putStat(p, "functions", functions);
    p = putStat(p, "records", records);
    p = putStat(p, "records_recompiled", recompiled);
    p = putStat(p, "modules", g_nMods);
    p = putStat(p, "jit_events", (UINT64)g_jitEvents);
    p = putStat(p, "recompiled_seen", (UINT64)g_recompiledSeen);
    p = putStat(p, "recompiled_had_code", (UINT64)g_recompiledHadCode);
    p = putStat(p, "dropped", (UINT64)g_dropped);
    p = putStat(p, "samples", (UINT64)g_samples);
    p = putStat(p, "sample_hits", (UINT64)g_sampleHits);
    writeFileAtomic(path, buf, (DWORD)(p - buf));
}

// Creates every missing directory of a backslash path (no shell32 dependency).
static void makeDirs(const wchar_t *dir) {
    wchar_t buf[MAX_PATH];
    lstrcpynW(buf, dir, MAX_PATH);
    for (wchar_t *p = buf + 3; *p; p++) {
        if (*p == L'\\') { *p = 0; CreateDirectoryW(buf, NULL); *p = L'\\'; }
    }
    CreateDirectoryW(buf, NULL);
}

// Snapshot under the lock, build and write outside it. fromExit: only try the lock (process exit).
static void flush(BOOL fromExit) {
    if (!g_dirty || !g_active) return;
    if (fromExit) {
        if (!TryEnterCriticalSection(&g_lock)) return;   // a killed thread may hold it
    } else {
        EnterCriticalSection(&g_lock);
    }
    g_dirty = 0;
    UINT32 nMods = g_nMods, n = 0;
    GnMethod *methods = (GnMethod *)heapAlloc(sizeof(GnMethod) * (g_nFuncs + 1));
    if (!methods) { LeaveCriticalSection(&g_lock); return; }
    for (UINT32 i = 0; i < kTableSize && n < g_nFuncs; i++) {
        const FuncEntry &e = g_funcs[i];
        if (e.fid && e.score) { methods[n].assembly = e.module; methods[n].token = e.token; methods[n].count = e.score; n++; }
    }
    LeaveCriticalSection(&g_lock);   // module entries are append-only, safe to read below nMods

    // Merge instantiations of one (module, token): largest count wins.
    qsort(methods, n, sizeof(GnMethod), cmpMethod);
    UINT32 m = 0;
    for (UINT32 i = 0; i < n; i++) {
        if (m && methods[m - 1].assembly == methods[i].assembly && methods[m - 1].token == methods[i].token) {
            if (methods[i].count > methods[m - 1].count) methods[m - 1].count = methods[i].count;
        } else {
            methods[m++] = methods[i];
        }
    }
    // Compact to the modules methods use.
    UINT32 *remap = (UINT32 *)heapAlloc(sizeof(UINT32) * (nMods + 1));
    GnAssembly *asms = (GnAssembly *)heapAlloc(sizeof(GnAssembly) * (nMods + 1));
    if (!remap || !asms || !m) { heapFree(remap); heapFree(asms); heapFree(methods); return; }
    UINT32 nAsms = 0;
    for (UINT32 i = 0; i < nMods; i++) remap[i] = UINT32_MAX;
    for (UINT32 i = 0; i < m; i++) {
        UINT32 mod = methods[i].assembly;
        if (remap[mod] == UINT32_MAX) {
            remap[mod] = nAsms;
            asms[nAsms].id = g_mods[mod].asmId;
            asms[nAsms].pathUtf8 = g_mods[mod].path ? g_mods[mod].path : "";
            nAsms++;
        }
        methods[i].assembly = remap[mod];
    }

    if (!g_outFile[0]) {
        if (g_outIsFile) {
            wchar_t dir[MAX_PATH];
            lstrcpynW(dir, g_outDir, MAX_PATH);
            wchar_t *slash = NULL;
            for (wchar_t *q = dir; *q; q++) if (*q == L'\\') slash = q;
            if (slash) { *slash = 0; makeDirs(dir); }
            lstrcpynW(g_outFile, g_outDir, MAX_PATH);
        } else {
            wchar_t dec[24];
            u64ToDec(g_startFiletime, dec);
            makeDirs(g_outDir);
            lstrcpynW(g_outFile, g_outDir, MAX_PATH);
            if (lstrlenW(g_outFile) + lstrlenW(g_exeName) + 64 < MAX_PATH) {
                appendW(g_outFile, L"\\"); appendW(g_outFile, g_exeName); appendW(g_outFile, L".");
                appendW(g_outFile, dec); appendW(g_outFile, L".gnm");
            } else {
                g_outFile[0] = 0;
            }
        }
    }
    size_t size = gn_output_size(asms, nAsms, m);
    uint8_t *buf = size <= 16u * 1024 * 1024 ? (uint8_t *)heapAlloc(size) : NULL;
    if (buf && g_outFile[0]) {
        gn_build_output(buf, asms, nAsms, methods, m);
        writeFileAtomic(g_outFile, buf, (DWORD)size);
        if (GetEnvironmentVariableW(L"GN_CLR_RECORDER_STATS", NULL, 0)) {
            UINT32 recompiled = 0;
            for (UINT32 i = 0; i < m; i++) recompiled += methods[i].count > kScoreCompiled;
            writeStats(n, m, recompiled);
        }
    }
    heapFree(buf); heapFree(remap); heapFree(asms); heapFree(methods);
}

static DWORD WINAPI flushThread(LPVOID) {
    while (WaitForSingleObject(g_stopEvent, kFlushMs) == WAIT_TIMEOUT) flush(FALSE);
    return 0;
}

// Optional low-rate sampler of the thread that started the runtime. Off unless GN_CLR_RECORDER_SAMPLE_HZ is set.
static DWORD WINAPI sampleThread(LPVOID) {
    DWORD period = 1000 / g_sampleHz;
    if (!period) period = 1;
    while (WaitForSingleObject(g_stopEvent, period) == WAIT_TIMEOUT) {
        CONTEXT ctx;
        ctx.ContextFlags = CONTEXT_CONTROL;
        if (SuspendThread(g_mainThread) == (DWORD)-1) break;
        BOOL got = GetThreadContext(g_mainThread, &ctx);
        ResumeThread(g_mainThread);
        InterlockedIncrement(&g_samples);
        FunctionID fid = 0;
        // Resolved after the resume, so a runtime lock held by the sampled thread cannot deadlock us.
        if (!got || FAILED(g_info->GetFunctionFromIP((LPCBYTE)ctx.Rip, &fid)) || !fid) continue;
        InterlockedIncrement(&g_sampleHits);
        recordFunction(fid, 1, FALSE);
    }
    return 0;
}

// ---- profiler object ---------------------------------------------------------------------------

class Recorder : public CallbackStubs {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_ICorProfilerCallback || riid == IID_ICorProfilerCallback2 ||
            riid == IID_ICorProfilerCallback3 || riid == IID_ICorProfilerCallback4 ||
            riid == IID_ICorProfilerCallback5 || riid == IID_ICorProfilerCallback6 ||
            riid == IID_ICorProfilerCallback7 || riid == IID_ICorProfilerCallback8 ||
            riid == IID_ICorProfilerCallback9 || riid == IID_ICorProfilerCallback10 ||
            riid == IID_ICorProfilerCallback11) {
            *ppv = static_cast<ICorProfilerCallback11 *>(this);
            return S_OK;
        }
        *ppv = NULL;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }   // one static instance per process
    ULONG STDMETHODCALLTYPE Release() override { return 1; }

    HRESULT STDMETHODCALLTYPE Initialize(IUnknown *unk) override {
        if (!unk || FAILED(unk->QueryInterface(IID_ICorProfilerInfo, (void **)&g_info))) return E_FAIL;
        unk->QueryInterface(IID_ICorProfilerInfo2, (void **)&g_info2);   // all CoreCLR versions have it
        DWORD n = GetEnvironmentVariableW(L"GN_RUNTIME_CAPTURE_OUTPUT", g_outDir, MAX_PATH);
        if (!n || n >= MAX_PATH - 80) return g_info->SetEventMask(COR_PRF_MONITOR_NONE);   // nothing to do
        for (wchar_t *p = g_outDir; *p; p++) if (*p == L'/') *p = L'\\';
        while (n > 3 && g_outDir[n - 1] == L'\\') g_outDir[--n] = 0;
        g_outIsFile = n > 4 && CompareStringOrdinal(g_outDir + n - 4, 4, L".gnm", 4, TRUE) == CSTR_EQUAL;

        wchar_t exe[MAX_PATH];
        exe[0] = 0;
        GetModuleFileNameW(NULL, exe, MAX_PATH);
        exe[MAX_PATH - 1] = 0;
        lstrcpynW(g_exeName, baseName(exe), MAX_PATH);

        FILETIME c, e, k, u;
        if (GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) {
            g_startFiletime = ((ULONGLONG)c.dwHighDateTime << 32) | c.dwLowDateTime;
        } else {
            GetSystemTimeAsFileTime(&c);
            g_startFiletime = ((ULONGLONG)c.dwHighDateTime << 32) | c.dwLowDateTime;
        }

        HRESULT hr = g_info->SetEventMask(kEventMask);
        if (FAILED(hr)) return hr;
        g_active = 1;
        g_stopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
        g_flushThread = CreateThread(NULL, 64 * 1024, flushThread, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);

        wchar_t hz[16];
        if (GetEnvironmentVariableW(L"GN_CLR_RECORDER_SAMPLE_HZ", hz, 16) && hz[0]) {
            DWORD v = 0;
            for (wchar_t *p = hz; *p >= L'0' && *p <= L'9'; p++) v = v * 10 + (*p - L'0');
            g_sampleHz = v > 1000 ? 1000 : v;
            if (g_sampleHz && DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_mainThread,
                                              THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, 0)) {
                g_sampleThread = CreateThread(NULL, 64 * 1024, sampleThread, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
            }
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE JITCompilationStarted(FunctionID fid, BOOL) override {
        InterlockedIncrement(&g_jitEvents);
        if (lookupFid(fid)) {
            InterlockedIncrement(&g_recompiledSeen);
            recordFunction(fid, kScoreRecompiled, TRUE);
            return S_OK;
        }
        // First JIT we see for it. If it already has native code (ReadyToRun), this is a recompile.
        UINT32 score = kScoreCompiled;
        ULONG32 ranges = 0;
        if (g_info2 && SUCCEEDED(g_info2->GetCodeInfo2(fid, 0, &ranges, NULL)) && ranges) {
            InterlockedIncrement(&g_recompiledHadCode);
            score = kScoreRecompiled;
        }
        recordFunction(fid, score, TRUE);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Shutdown() override {
        if (!g_active) return S_OK;
        if (g_stopEvent) SetEvent(g_stopEvent);
        if (g_flushThread) WaitForSingleObject(g_flushThread, 5000);
        if (g_sampleThread) WaitForSingleObject(g_sampleThread, 5000);
        g_dirty = 1;
        flush(FALSE);
        g_active = 0;
        return S_OK;
    }
};

static Recorder *g_recorder;
alignas(Recorder) static unsigned char g_recorderStorage[sizeof(Recorder)];

class Factory : public IClassFactory {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
        if (riid == IID_IUnknown || riid == IID_IClassFactory) { *ppv = this; return S_OK; }
        *ppv = NULL;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown *outer, REFIID riid, void **ppv) override {
        if (outer) return CLASS_E_NOAGGREGATION;
        if (!g_recorder) g_recorder = new (g_recorderStorage) Recorder();
        return g_recorder->QueryInterface(riid, ppv);
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL) override { return S_OK; }
};

extern "C" HRESULT STDAPICALLTYPE DllGetClassObject(REFCLSID clsid, REFIID riid, LPVOID *ppv) {
    static Factory *factory;
    alignas(Factory) static unsigned char storage[sizeof(Factory)];
    if (!ppv) return E_POINTER;
    *ppv = NULL;
    if (clsid != CLSID_Recorder) return CLASS_E_CLASSNOTAVAILABLE;
    if (!factory) factory = new (storage) Factory();
    return factory->QueryInterface(riid, ppv);
}

extern "C" HRESULT STDAPICALLTYPE DllCanUnloadNow() { return S_FALSE; }

extern "C" BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        InitializeCriticalSection(&g_lock);
    } else if (reason == DLL_PROCESS_DETACH && reserved) {
        // ExitProcess without a runtime Shutdown callback: last chance, never blocks on the lock.
        flush(TRUE);
    }
    return TRUE;
}
