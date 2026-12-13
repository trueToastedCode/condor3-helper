// c3helper.exe - 64-bit data server for the Condor 3 mod (see include/c3h_proto.h, README.md, docs/AUTOGEN_RE.md).
//
// Holds a landscape's complete autogen (Autogen/oXXYY.c3d + textures) in 64-bit memory, cut into chunks with several levels
// of detail, and hands single chunks / textures to the 32-bit game through shared memory. Started by the mod:
//     c3helper.exe --pid <Condor.exe pid> [--log <file>]
// The mod creates the shared objects (Local\c3h_<pid>_*) before starting us; we exit when the game exits or on C3H_REQ_QUIT.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#define PSAPI_VERSION 2                                           // K32GetProcessMemoryInfo from kernel32
#include <psapi.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdarg.h>
#include "c3h_proto.h"
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#include "third_party/stb_image.h"                                // public domain (github.com/nothings/stb)

static FILE* g_log;
static void Log(const char* fmt, ...) {
    va_list ap; SYSTEMTIME t; char line[1024];                       // one fprintf per line: OPEN logs from several threads
    if (!g_log) return;
    GetLocalTime(&t);
    va_start(ap, fmt); _vsnprintf(line, sizeof line - 1, fmt, ap); va_end(ap); line[sizeof line - 1] = 0;
    fprintf(g_log, "%02d:%02d:%02d.%03d %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, line); fflush(g_log);
}

// ---- small helpers -------------------------------------------------------------------------------------------
typedef struct { uint8_t* p; size_t n; } Buf;
static Buf ReadFileAll(const char* path) {
    Buf b = {0, 0}; FILE* f = fopen(path, "rb"); long long n;
    if (!f) return b;
    _fseeki64(f, 0, SEEK_END); n = _ftelli64(f); _fseeki64(f, 0, SEEK_SET);
    b.p = (uint8_t*)malloc((size_t)n + 1);
    if (b.p && fread(b.p, 1, (size_t)n, f) == (size_t)n) b.n = (size_t)n; else { free(b.p); b.p = NULL; }
    fclose(f);
    return b;
}
// The same with a low I/O priority (big landscapes: tiles are read while the game flies and streams its own terrain from the same
// disk; on a hard disk the game's reads must come first or it freezes for seconds). 16 MB pieces, sequential.
typedef BOOL (WINAPI *SetFileInfoFn)(HANDLE, int, LPVOID, DWORD);
static void LowIoPriority(HANDLE h) {
    static SetFileInfoFn fn; static int tried; int hint = 1;                  // FileIoPriorityHintInfo (12) = IoPriorityHintLow (1)
    if (!tried) { tried = 1; fn = (SetFileInfoFn)(void*)GetProcAddress(GetModuleHandleA("kernel32.dll"), "SetFileInformationByHandle"); }
    if (fn) fn(h, 12, &hint, sizeof hint);
}
static Buf ReadFileLow(const char* path) {
    Buf b = {0, 0}; LARGE_INTEGER sz; size_t got = 0;
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (h == INVALID_HANDLE_VALUE) return b;
    LowIoPriority(h);
    if (GetFileSizeEx(h, &sz) && (b.p = (uint8_t*)malloc((size_t)sz.QuadPart + 1)) != NULL)
        while (got < (size_t)sz.QuadPart) {
            DWORD n = 0, want = (DWORD)((size_t)sz.QuadPart - got > (16u << 20) ? (16u << 20) : (size_t)sz.QuadPart - got);
            if (!ReadFile(h, b.p + got, want, &n, NULL) || !n) break;
            got += n;
        }
    CloseHandle(h);
    if (b.p && got == (size_t)sz.QuadPart) b.n = got; else { free(b.p); b.p = NULL; }
    return b;
}
typedef struct { uint8_t* p; size_t n, cap; } Out;
static void* OutAdd(Out* o, const void* src, size_t n) {
    void* dst;
    if (o->n + n > o->cap) { size_t c = o->cap ? o->cap * 2 : 65536; while (c < o->n + n) c *= 2; o->p = (uint8_t*)realloc(o->p, c); o->cap = c; }
    dst = o->p + o->n;
    if (src) memcpy(dst, src, n); else memset(dst, 0, n);
    o->n += n;
    return dst;
}

// ---- C3D -----------------------------------------------------------------------------------------------------
typedef struct { char name[32], tex[260]; uint32_t fv, nv, fi, ni; float color[4], params[3]; } C3dObj;
typedef struct { int nobj; C3dObj* obj; uint32_t nverts, nidx; C3hVertex* v; uint32_t* idx; Buf file; } C3d;

static int ParseC3d(C3d* m, Buf b) {
    size_t o = 3; uint32_t ng, i; const uint8_t* d = b.p;
    memset(m, 0, sizeof *m); m->file = b;
#define NEED(k) do { if (o + (k) > b.n) return 0; } while (0)
    if (b.n < 7 || memcmp(d, "C3D", 3)) return 0;
    NEED(4); memcpy(&ng, d + o, 4); o += 4 + 8 * (size_t)ng;
    NEED(4); memcpy(&i, d + o, 4); o += 4; m->nobj = (int)i;
    m->obj = (C3dObj*)calloc(m->nobj ? m->nobj : 1, sizeof(C3dObj));
    for (i = 0; i < (uint32_t)m->nobj; i++) {
        C3dObj* ob = &m->obj[i]; uint8_t l;
        NEED(1); l = d[o++]; NEED(l); memcpy(ob->name, d + o, l < 31 ? l : 31); o += l;
        NEED(16); memcpy(&ob->fv, d + o, 4); memcpy(&ob->nv, d + o + 4, 4); memcpy(&ob->fi, d + o + 8, 4); memcpy(&ob->ni, d + o + 12, 4); o += 16;
        NEED(1); l = d[o++]; NEED(l); memcpy(ob->tex, d + o, l); o += l;
        NEED(28); memcpy(ob->color, d + o, 16); memcpy(ob->params, d + o + 16, 12); o += 28;
    }
    NEED(4); memcpy(&m->nverts, d + o, 4); o += 4; NEED((size_t)m->nverts * 32); m->v = (C3hVertex*)(d + o); o += (size_t)m->nverts * 32;
    NEED(4); memcpy(&m->nidx, d + o, 4); o += 4; NEED((size_t)m->nidx * 4); m->idx = (uint32_t*)(d + o);
#undef NEED
    for (i = 0; i < (uint32_t)m->nobj; i++) {
        C3dObj* ob = &m->obj[i];
        if (ob->fi + ob->ni > m->nidx) return 0;
    }
    return 1;
}

// ---- landscape state -----------------------------------------------------------------------------------------
// Every chunk has LODS levels. The chain per tile is built from the detail sets the compiler wrote (Autogen/lods.txt: the tile's
// full-detail file first, then coarser sets such as o0201_L19.c3d / o0201_L17.c3d made from the export's own coarser levels), and
// the remaining levels are vertex clustering of the coarsest set. Without lods.txt (older landscapes): full, 8 m, 24 m, 72 m clustering.
// Each level carries a geometric error in metres; the mod picks a chunk's level by how large that error looks on screen.
#define LODS C3H_MAX_LOD
static const int kTexLod[LODS] = { 0, 1, 3, 5 };                // default mip levels dropped per LOD (2048 -> 1024 -> 256 -> 64)

typedef struct { Buf blob[LODS]; } ChunkData;                    // ready-to-send C3hChunk answers
static char       g_dir[MAX_PATH];                                // landscape folder
static uint32_t   g_tx, g_ty, g_cpt = 4;                          // tiles, chunks per tile side
static float      g_tile = 5760.0f;
static C3hChunkInfo* g_info; static ChunkData* g_chunks; static uint32_t g_nchunks;
static char     (*g_tex)[260]; static volatile uint32_t g_ntex;  // texture paths relative to Autogen/
static uint32_t   g_texCap;                                       // allocated entries (big landscapes: fixed at OPEN, = n_textures for the mod)
static int32_t*   g_texHash; static uint32_t g_texHashCap;       // name -> id (open addressing, lower-case FNV)
static Buf*       g_texfile;                                      // loaded on demand / ahead, kept up to g_texBudget (least recently used go)
static DWORD*     g_texLast; static uint64_t g_texCacheBytes, g_texBudget = 384ull << 20; static unsigned g_texEvicted, g_texAhead;
static CRITICAL_SECTION g_texFileLock;                            // g_texfile / g_texLast / g_texCacheBytes (main loop and worker)

// ---- memory ------------------------------------------------------------------------------------------------------
// The helper is 64-bit: it may hold far more than the game could. What it holds (chunk answers that also exist in a cache file,
// texture files) is a cache in front of the disk and grows as long as the machine has memory to spare: only while more than
// g_ramReserve stays available (free memory plus Windows' file cache) for the game, Windows and other programs, and at most g_ramCap.
// When the available memory drops below the reserve (the game loads, another program starts), the least recently used is let go
// (MemTrim, worker thread). Both come from agstream.txt (MemSettings, at OPEN): mem_keep_gb (default 4) = the reserve,
// mem_max_gb (default 0 = no maximum of its own) = the cap.
static uint64_t   g_ramCap, g_ramReserve, g_ramChunks; static unsigned g_ramEvicted, g_aheadLoaded, g_ramHits;
static float      g_memKeepGb = 4.0f, g_memMaxGb = 0.0f;
static void MemSettings(void) {                                  // applies g_memKeepGb / g_memMaxGb
    MEMORYSTATUSEX ms; uint64_t tot, keep;
    ms.dwLength = sizeof ms; GlobalMemoryStatusEx(&ms); tot = ms.ullTotalPhys;
    keep = (uint64_t)((double)g_memKeepGb * (1ull << 30));
    if (keep < (1ull << 30)) keep = 1ull << 30;                  // at least 1 GB stays available
    if (keep > tot - (1ull << 30)) keep = tot - (1ull << 30);
    g_ramReserve = keep;
    g_ramCap = g_memMaxGb > 0 ? (uint64_t)((double)g_memMaxGb * (1ull << 30)) : tot;
    if (g_ramCap < (512ull << 20)) g_ramCap = 512ull << 20;
    g_texBudget = (g_ramCap < tot / 2 ? g_ramCap : tot / 2) / 4; if (g_texBudget < (384ull << 20)) g_texBudget = 384ull << 20;
}
static void MemInit(void) { MemSettings(); }
static int64_t MemHeadroom(void) {                                // bytes that may still be taken (< 0: give back)
    MEMORYSTATUSEX ms; int64_t h, c; ms.dwLength = sizeof ms; GlobalMemoryStatusEx(&ms);
    h = (int64_t)ms.ullAvailPhys - (int64_t)g_ramReserve;
    c = (int64_t)g_ramCap - (int64_t)(g_ramChunks + g_texCacheBytes);
    return h < c ? h : c;
}
static int MemRoom(uint64_t n) { return MemHeadroom() > (int64_t)n + (256ll << 20); }
static uint8_t  (*g_texDrop)[LODS];                               // mip levels to drop per texture and LOD (0xff = kTexLod):
                                                                  // a detail set's own atlas pages are already coarse -> 0
static CRITICAL_SECTION g_texLock;                                // TexId is called from the OPEN worker threads

// Big landscapes cannot be cut up at OPEN: Slovenia3 (native) has 2802 autogen tiles, a photo-scenery city a few GB per tile. Above
// LAZY_TILES tiles OPEN only lists the tiles: every tile gets a g_cpt x g_cpt grid of chunk slots, and a tile is read and cut in the
// background (LazyWorker, low I/O priority) the first time one of its chunks is asked for; meanwhile the answer is "pending" and the
// mod streams other chunks. Dense parts are split like at OPEN (adaptive, SPLIT_BYTES); their pieces get extra slots (indices from
// g_nbase up to g_cap) that the mod learns from a "layout" answer. A cut tile is written to a cache file
// (<game>\postfx\agcache\<landscape>\tXXXYYY.c3hc) and its chunks are read from there on demand, so the helper holds almost nothing in memory and the next
// flight starts with every cached tile known at once. Without a cache file (disk full) the chunks stay in memory (up to g_lazyBudget,
// least recently used tiles are dropped and read again when needed).
#define LAZY_TILES   64
#define NO_SLOT      0xffffffffu
static int        g_lazy;
static uint32_t   g_nbase, g_cap, g_nextExtra;                    // base slots, slots in all, next free extra slot
static uint32_t*  g_slotTile;                                     // tile (job index) of every slot
static uint64_t*  g_off;                                          // [slot * LODS]: offset of the answer in the tile's cache file (0 = none)
static volatile LONG* g_tileState;                                // 0 = not read, 1 = wanted, 3 = being read, 2 = chunks ready
static DWORD*     g_tileUse; static DWORD* g_tileReq; static float* g_tileDist;
static uint32_t*  g_tileFirstExtra; static uint32_t* g_tileNExtra; static uint8_t* g_tileSent;
static HANDLE*    g_tileFile;                                     // cache file (read), NULL = chunks in memory
static int32_t**  g_tileTexMap; static uint32_t* g_tileNTex;      // cache file texture index -> texture id
static uint64_t*  g_tileBytes; static uint64_t g_lazyBytes, g_lazyBudget; static unsigned g_tilesRead, g_tilesDropped, g_tilesCached, g_cacheHits;
static CRITICAL_SECTION g_tileLock; static HANDLE g_workEv; static volatile int g_busyTile = -1, g_aheadBusy;
static char       g_cacheDir[MAX_PATH];
static DWORD*     g_blobUse;                                      // [slot * LODS]: last time the answer in memory was served or loaded
static HANDLE*    g_tileFileBg;                                   // the worker's own handle of a cache file (low I/O priority)
static C3hPrefetchItem* g_pref; static uint32_t g_npref; static volatile LONG g_prefGen; static CRITICAL_SECTION g_prefLock;
// cache files: coarse part (g_tileFile) and fine part (g_tileFine) of every tile, what the disk holds, the clean-up rules
static HANDLE*    g_tileFine; static HANDLE* g_tileFineBg;        // fine cache file (NULL = none: not cut yet, or deleted far away)
static uint32_t*  g_tileFineMask;                                 // the tile's fine LODs (level 19 and finer), stored in the fine file
static volatile LONG* g_fineState;                                // 0 = fine part not there, 3 = being cut again, 2 = there
static DWORD*     g_fineWant; static float* g_fineDist;           // a fine answer was wanted while not there: when, how far
static uint64_t*  g_tileDiskBytes; static uint64_t* g_tileFineBytes;
static uint64_t   g_diskThis, g_diskOthers; static unsigned g_delFine, g_delAll, g_delOther, g_finePending;
static float      g_fineKm = 30.0f, g_keepKm = 60.0f, g_capGb = 200.0f, g_minFreeGb = 20.0f;   // <game>\postfx\agstream.txt cache_*
static double     g_needR = 17000.0;                              // what the mod may want (view range + look-ahead), from PREFETCH
static volatile LONG g_camKnown; static volatile double g_camX, g_camY;   // camera (world, x west / y north), from PREFETCH
static char       g_gameDir[MAX_PATH];
static char       g_cacheRoot[MAX_PATH];                          // folder of the landscapes' cache folders: <cache_dir>\agcache or <game>\postfx\agcache
static char       g_cacheDirCfg[MAX_PATH];                        // cache_dir from agstream.txt (empty = <game>\postfx)
typedef struct { char name[MAX_PATH]; uint64_t bytes; FILETIME used; } OtherLs;   // cache folders of the other landscapes
static OtherLs*   g_others; static int g_nothers;

static uint32_t NameHash(const char* s) { uint32_t h = 2166136261u; for (; *s; s++) { unsigned c = (unsigned char)*s; if (c >= 'A' && c <= 'Z') c += 32; h = (h ^ c) * 16777619u; } return h; }
static void TexArrays(uint32_t cap) {                             // (re)allocates the per-texture arrays for cap entries
    uint32_t i;
    g_tex = realloc(g_tex, (size_t)cap * sizeof *g_tex); g_texfile = realloc(g_texfile, (size_t)cap * sizeof *g_texfile);
    g_texDrop = realloc(g_texDrop, (size_t)cap * sizeof *g_texDrop); g_texLast = realloc(g_texLast, (size_t)cap * sizeof *g_texLast);
    for (i = g_texCap; i < cap; i++) { g_tex[i][0] = 0; memset(&g_texfile[i], 0, sizeof(Buf)); memset(g_texDrop[i], 0xff, LODS); g_texLast[i] = 0; }
    g_texCap = cap;
}
// texture id for a path (new ids as needed); drop >= 0 records the mip levels to drop at that LOD
static int TexId(const char* t, int lod, int drop) {
    uint32_t h, i; int r = -1;
    if (!t[0]) return -1;
    EnterCriticalSection(&g_texLock);
    if (g_texHashCap < (g_ntex + 1) * 2) {                       // grow the hash table
        uint32_t nc = 4096; while (nc < (g_ntex + 1) * 4) nc <<= 1;
        free(g_texHash); g_texHash = malloc((size_t)nc * 4); memset(g_texHash, 0xff, (size_t)nc * 4); g_texHashCap = nc;
        for (i = 0; i < g_ntex; i++) { h = NameHash(g_tex[i]) & (nc - 1); while (g_texHash[h] >= 0) h = (h + 1) & (nc - 1); g_texHash[h] = (int32_t)i; }
    }
    h = NameHash(t) & (g_texHashCap - 1);
    while (g_texHash[h] >= 0) { if (!_stricmp(g_tex[g_texHash[h]], t)) { r = g_texHash[h]; break; } h = (h + 1) & (g_texHashCap - 1); }
    if (r < 0) {
        if (g_ntex >= g_texCap) {
            if (g_lazy) { static int nl; if (nl++ < 5) Log("texture %s: more textures than the %u reserved, drawn without", t, g_texCap); LeaveCriticalSection(&g_texLock); return -1; }
            TexArrays(g_texCap ? g_texCap * 2 : 1024);
        }
        strncpy(g_tex[g_ntex], t, 259); g_tex[g_ntex][259] = 0;
        r = (int)g_ntex; g_texHash[h] = r;
        MemoryBarrier(); g_ntex++;
    }
    if (drop >= 0) g_texDrop[r][lod] = (uint8_t)drop;
    LeaveCriticalSection(&g_texLock);
    return r;
}
// files below Autogen\ other than models and lists = the textures the models can use (upper bound for the ids of big landscapes)
static uint32_t CountTextureFiles(const char* dir, int depth) {
    char p[MAX_PATH * 2]; WIN32_FIND_DATAA fd; HANDLE h; uint32_t n = 0;
    _snprintf(p, sizeof p, "%s\\*", dir);
    if ((h = FindFirstFileA(p, &fd)) == INVALID_HANDLE_VALUE) return 0;
    do {
        const char* e = strrchr(fd.cFileName, '.');
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (fd.cFileName[0] != '.' && depth < 4) { _snprintf(p, sizeof p, "%s\\%s", dir, fd.cFileName); n += CountTextureFiles(p, depth + 1); }
        } else if (!e || (_stricmp(e, ".c3d") && _stricmp(e, ".txt") && _stricmp(e, ".c3hc"))) n++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return n;
}

// open-addressing map uint64 key -> int32 value (vertex clustering)
typedef struct { uint64_t* k; int32_t* v; size_t cap; } Map;
static void MapInit(Map* m, size_t n) { m->cap = 64; while (m->cap < n * 2) m->cap <<= 1; m->k = malloc(m->cap * 8); m->v = malloc(m->cap * 4); memset(m->k, 0xff, m->cap * 8); }
static void MapFree(Map* m) { free(m->k); free(m->v); }
static int32_t* MapSlot(Map* m, uint64_t key, int* isNew) {
    size_t h = (size_t)((key * 0x9E3779B97F4A7C15ull) >> 20) & (m->cap - 1);
    while (m->k[h] != ~0ull && m->k[h] != key) h = (h + 1) & (m->cap - 1);
    *isNew = m->k[h] == ~0ull; m->k[h] = key;
    return &m->v[h];
}

// Builds the answer for one chunk at one LOD from triangle lists per object (tri = index of the first index of a triangle).
// cell 0 = the triangles as they are, else vertex clustering with that cell size (metres).
typedef struct { uint32_t* t; uint32_t n, cap; } TriList;
static void TriAdd(TriList* tl, uint32_t t) { if (tl->n == tl->cap) { tl->cap = tl->cap ? tl->cap * 2 : 256; tl->t = realloc(tl->t, tl->cap * 4); } tl->t[tl->n++] = t; }
static uint32_t BuildChunk(Buf* out, const C3d* m, int tx, int ty, int lod, const TriList* perObj, float cell, int drop, float bmin[3], float bmax[3]) {
    Out o = {0}; C3hChunk* h; uint32_t nparts = 0, nv = 0, ni = 0, tris = 0; int ob;
    C3hPart* parts; Out verts = {0}, idx = {0};
    float uvq = cell > 0 ? 128.0f / cell : 0;                    // texture-coordinate grouping (atlas fraction): 8 m -> 16, 24 m -> 5.3
    if (uvq > 0 && uvq < 2) uvq = 2;
    parts = calloc(m->nobj ? m->nobj : 1, sizeof(C3hPart));
    for (ob = 0; ob < m->nobj; ob++) {
        const TriList* tl = &perObj[ob]; Map map; uint32_t k, firstV = nv, firstI = ni;
        float* acc = NULL; uint32_t nacc = 0, cap = 0;
        if (!tl->n) continue;
        MapInit(&map, (size_t)tl->n * 3);
        for (k = 0; k < tl->n; k++) {
            uint32_t c, out3[3]; int j;
            for (j = 0; j < 3; j++) {
                uint32_t vi = m->idx[tl->t[k] + j]; const C3hVertex* v = &m->v[vi]; uint64_t key; int isNew; int32_t* s;
                if (cell <= 0) key = vi;
                else {
                    int64_t qx = (int64_t)floorf(v->pos[0] / cell) + 4096, qy = (int64_t)floorf(v->pos[1] / cell) + 4096;
                    int64_t qz = (int64_t)floorf(v->pos[2] / cell) + 1024;
                    int64_t qu = (int64_t)floorf(v->uv[0] * uvq) & 255, qv = (int64_t)floorf(v->uv[1] * uvq) & 255;
                    key = ((uint64_t)(qx & 0x3fff) << 42) | ((uint64_t)(qy & 0x3fff) << 28) | ((uint64_t)(qz & 0xfff) << 16) | ((uint64_t)qu << 8) | (uint64_t)qv;
                }
                s = MapSlot(&map, key, &isNew);
                if (isNew) {
                    *s = (int32_t)nacc;
                    if (nacc == cap) { cap = cap ? cap * 2 : 1024; acc = realloc(acc, (size_t)cap * 9 * sizeof(float)); }
                    memset(acc + (size_t)nacc * 9, 0, 9 * sizeof(float)); nacc++;
                }
                {   float* a = acc + (size_t)*s * 9;
                    a[0] += v->pos[0]; a[1] += v->pos[1]; a[2] += v->pos[2]; a[3] += v->normal[0]; a[4] += v->normal[1]; a[5] += v->normal[2];
                    a[6] += v->uv[0]; a[7] += v->uv[1]; a[8] += 1.0f; }
                out3[j] = (uint32_t)*s;
            }
            if (out3[0] == out3[1] || out3[1] == out3[2] || out3[0] == out3[2]) continue;    // collapsed by clustering
            for (c = 0; c < 3; c++) { uint32_t g = firstV + out3[c]; OutAdd(&idx, &g, 4); }
            ni += 3; tris++;
        }
        for (k = 0; k < nacc; k++) {   // cluster averages -> vertices
            float* a = acc + (size_t)k * 9; C3hVertex v; float w = 1.0f / a[8], l;
            v.pos[0] = a[0] * w; v.pos[1] = a[1] * w; v.pos[2] = a[2] * w;
            l = sqrtf(a[3] * a[3] + a[4] * a[4] + a[5] * a[5]); if (l < 1e-6f) { a[3] = 0; a[4] = 0; a[5] = 1; l = 1; }
            v.normal[0] = a[3] / l; v.normal[1] = a[4] / l; v.normal[2] = a[5] / l;
            v.uv[0] = a[6] * w; v.uv[1] = a[7] * w;
            OutAdd(&verts, &v, sizeof v);
            { int q; for (q = 0; q < 3; q++) { if (v.pos[q] < bmin[q]) bmin[q] = v.pos[q]; if (v.pos[q] > bmax[q]) bmax[q] = v.pos[q]; } }
        }
        nv += nacc;
        free(acc); MapFree(&map);
        if (ni == firstI) { nv = firstV; verts.n = (size_t)firstV * sizeof(C3hVertex); continue; }
        {   C3hPart* p = &parts[nparts++]; const C3dObj* so = &m->obj[ob];
            p->first_vertex = firstV; p->vertex_count = nv - firstV; p->first_index = firstI; p->index_count = ni - firstI;
            p->texture = TexId(so->tex, lod, drop); memcpy(p->color, so->color, 16); memcpy(p->params, so->params, 12);
            strncpy(p->name, so->name, 31); }
    }
    if (nparts) {
        h = (C3hChunk*)OutAdd(&o, NULL, sizeof *h);
        h->tile_x = (int16_t)tx; h->tile_y = (int16_t)ty; h->lod = (uint32_t)lod; h->n_parts = nparts; h->n_verts = nv; h->n_indices = ni;
        OutAdd(&o, parts, nparts * sizeof(C3hPart)); OutAdd(&o, verts.p, verts.n); OutAdd(&o, idx.p, idx.n);
    }
    free(parts); free(verts.p); free(idx.p);
    out->p = o.p; out->n = o.n;
    return tris;
}

// Adaptive chunks: a chunk whose full-detail answer would exceed SPLIT_BYTES is cut into four (by triangle centroid), again and
// again up to SPLIT_DEPTH times. Dense photogrammetry (e.g. level-20 exports) otherwise gives 50-150 MB chunks that do not fit the
// arena; they were dropped and the game showed the 8 m LOD up close. Sparse areas keep their big chunks.
// The chunk regions come from the full-detail file; the coarser sets are cut along the same regions (by triangle centroid).
#define SPLIT_BYTES (20u << 20)
#define SPLIT_DEPTH 4                   // base grid g_cpt x g_cpt per tile -> at most (g_cpt << 4)^2 chunks (90 m with g_cpt = 4)
typedef struct { C3hChunkInfo inf; ChunkData cd; int gx, gy, span; TriList* lists0; } Leaf;
typedef struct {
    int tx, ty, nsrc, level[LODS]; char file[LODS][64];            // input: detail sets, finest first (level 0 = unknown)
    int nsrc0; uint64_t srcSize[LODS], srcTime[LODS];              // the input files as listed at OPEN (cache file check)
    const C3d* m; Leaf* leaf; uint32_t nleaf, cap, split;          // output
    uint64_t tris[LODS], bytes[LODS]; uint32_t nobj, nverts, ntris; DWORD ms;
} TileJob;

static void EmitChunk(TileJob* e, TriList* per, float x0, float y0, float size, int depth, int gx, int gy) {
    const C3d* m = e->m; uint64_t ntris = 0; int ob, split; C3hChunkInfo inf; ChunkData cd;
    for (ob = 0; ob < m->nobj; ob++) ntris += per[ob].n;
    if (!ntris) return;
    memset(&inf, 0, sizeof inf); memset(&cd, 0, sizeof cd);
    inf.min[0] = inf.min[1] = inf.min[2] = 1e30f; inf.max[0] = inf.max[1] = inf.max[2] = -1e30f;
    split = depth < SPLIT_DEPTH && ntris * 44 > SPLIT_BYTES;                               // estimate: 12 B indices + ~1 vertex (32 B) per triangle
    if (!split) {
        inf.tris[0] = BuildChunk(&cd.blob[0], m, e->tx, e->ty, 0, per, 0, 0, inf.min, inf.max);
        split = depth < SPLIT_DEPTH && cd.blob[0].n > SPLIT_BYTES && ntris > 1;
        if (split) { free(cd.blob[0].p); cd.blob[0].p = NULL; cd.blob[0].n = 0; }
    }
    if (split) {
        float h = size * 0.5f; TriList* kids = calloc((size_t)4 * (m->nobj ? m->nobj : 1), sizeof(TriList)); uint32_t k; int q;
        for (ob = 0; ob < m->nobj; ob++) for (k = 0; k < per[ob].n; k++) {
            uint32_t t = per[ob].t[k]; const float* a = m->v[m->idx[t]].pos; const float* b = m->v[m->idx[t + 1]].pos; const float* c = m->v[m->idx[t + 2]].pos;
            float x = (a[0] + b[0] + c[0]) / 3.0f, y = (a[1] + b[1] + c[1]) / 3.0f;
            q = (x >= x0 + h) * 2 + (y >= y0 + h);
            TriAdd(&kids[(size_t)q * m->nobj + ob], t);
        }
        e->split++;
        for (q = 0; q < 4; q++) EmitChunk(e, &kids[(size_t)q * m->nobj], x0 + (q >> 1) * h, y0 + (q & 1) * h, h, depth + 1, gx * 2 + (q >> 1), gy * 2 + (q & 1));
        for (k = 0; k < (uint32_t)(4 * m->nobj); k++) free(kids[k].t);
        free(kids);
        return;
    }
    if (e->nleaf == e->cap) { e->cap = e->cap ? e->cap * 2 : 32; e->leaf = realloc(e->leaf, e->cap * sizeof *e->leaf); }
    {   Leaf* L = &e->leaf[e->nleaf++];
        L->inf = inf; L->cd = cd; L->span = 1 << (SPLIT_DEPTH - depth);
        L->gx = gx << (SPLIT_DEPTH - depth); L->gy = gy << (SPLIT_DEPTH - depth);   // on the finest grid
        L->lists0 = calloc(m->nobj ? m->nobj : 1, sizeof(TriList));
        for (ob = 0; ob < m->nobj; ob++) if (per[ob].n) {
            L->lists0[ob].t = malloc((size_t)per[ob].n * 4); memcpy(L->lists0[ob].t, per[ob].t, (size_t)per[ob].n * 4);
            L->lists0[ob].n = L->lists0[ob].cap = per[ob].n;
        } }
}

// geometric error (metres) of a source level: ~1/64 of the 3D-tile edge at that level (L20 0.6 m, L19 1.2 m, L17 4.8 m)
static float LevelError(int level) { return level > 0 ? (float)(40075016.7 / (double)(1u << (level > 30 ? 30 : level)) / 64.0) : 0.5f; }

static int LoadC3d(C3d* m, const char* file) {
    char p[MAX_PATH * 2]; Buf f;
    _snprintf(p, sizeof p, "%s\\Autogen\\%s", g_dir, file); f = g_lazy ? ReadFileLow(p) : ReadFileAll(p);
    if (!f.p || !ParseC3d(m, f)) { free(f.p); memset(m, 0, sizeof *m); return 0; }
    return 1;
}

static void ProcessTile(TileJob* J) {
    C3d src[LODS]; int s, l, ob, ci, cj, n = g_cpt, G = (int)g_cpt << SPLIT_DEPTH; uint32_t t, i;
    int srcOf[LODS], dropOf[LODS]; float cellOf[LODS], errOf[LODS]; TriList* lists; TriList* setLists[LODS] = {0}; int32_t* owner; DWORD t0 = GetTickCount();
    memset(src, 0, sizeof src);
    if (!LoadC3d(&src[0], J->file[0])) { Log("tile %d %d: cannot read/parse %s", J->tx, J->ty, J->file[0]); return; }
    for (s = 1; s < J->nsrc; s++) if (!LoadC3d(&src[s], J->file[s])) { Log("tile %d %d: cannot read %s, set ignored", J->tx, J->ty, J->file[s]); J->nsrc = s; break; }
    // the LOD chain: the sets, then clustering of the coarsest set (cell 8 m or 4x the set's error, then x3 per level)
    for (l = 0; l < LODS; l++) {
        if (l < J->nsrc) { srcOf[l] = l; cellOf[l] = 0; errOf[l] = LevelError(J->level[l]); dropOf[l] = 0; }
        else {
            srcOf[l] = J->nsrc - 1; dropOf[l] = 2 * (l - J->nsrc) + 1;           // 1, 3, 5 below the coarsest set
            cellOf[l] = cellOf[l - 1] > 0 ? cellOf[l - 1] * 3.0f : (4.0f * errOf[l - 1] > 8.0f ? 4.0f * errOf[l - 1] : 8.0f);
            errOf[l] = cellOf[l] * 0.5f;
        }
    }
    // full detail: triangle lists per base chunk and object (by centroid), adaptive split -> leaves with LOD 0
    J->m = &src[0];
    lists = calloc((size_t)n * n * (src[0].nobj ? src[0].nobj : 1), sizeof(TriList));
    for (ob = 0; ob < src[0].nobj; ob++) {
        const C3dObj* so = &src[0].obj[ob]; const C3d* m = &src[0];
        for (t = so->fi; t + 2 < so->fi + so->ni; t += 3) {
            const float* a; const float* b; const float* c; float x, y;
            if (m->idx[t] >= m->nverts || m->idx[t + 1] >= m->nverts || m->idx[t + 2] >= m->nverts) continue;
            a = m->v[m->idx[t]].pos; b = m->v[m->idx[t + 1]].pos; c = m->v[m->idx[t + 2]].pos;
            x = (a[0] + b[0] + c[0]) / 3.0f; y = (a[1] + b[1] + c[1]) / 3.0f;
            ci = (int)floorf((x + g_tile * 0.5f) / (g_tile / n)); cj = (int)floorf((y + g_tile * 0.5f) / (g_tile / n));
            if (ci < 0) ci = 0; if (ci >= n) ci = n - 1; if (cj < 0) cj = 0; if (cj >= n) cj = n - 1;
            TriAdd(&lists[((size_t)ci * n + cj) * src[0].nobj + ob], t);
        }
    }
    {   float cs = g_tile / n;
        for (ci = 0; ci < n; ci++) for (cj = 0; cj < n; cj++)
            EmitChunk(J, &lists[((size_t)ci * n + cj) * src[0].nobj], -g_tile * 0.5f + ci * cs, -g_tile * 0.5f + cj * cs, cs, 0, ci, cj);
        for (t = 0; t < (uint32_t)(n * n * src[0].nobj); t++) free(lists[t].t);
        free(lists); }
    // which leaf owns each cell of the finest grid (cells without full detail: the nearest leaf, so coarse triangles there are kept)
    owner = malloc((size_t)G * G * 4);
    for (i = 0; i < (uint32_t)(G * G); i++) owner[i] = -1;
    for (i = 0; i < J->nleaf; i++) { const Leaf* L = &J->leaf[i]; int x, y; for (x = 0; x < L->span; x++) for (y = 0; y < L->span; y++) owner[(L->gx + x) * G + L->gy + y] = (int32_t)i; }
    for (ci = 0; ci < G && J->nleaf; ci++) for (cj = 0; cj < G; cj++) if (owner[ci * G + cj] < 0) {
        float bd = 1e30f; int32_t bi = 0;
        for (i = 0; i < J->nleaf; i++) { const Leaf* L = &J->leaf[i]; float dx = L->gx + L->span * 0.5f - (ci + 0.5f), dy = L->gy + L->span * 0.5f - (cj + 0.5f), d = dx * dx + dy * dy; if (d < bd) { bd = d; bi = (int32_t)i; } }
        owner[ci * G + cj] = -2 - bi;
    }
    // coarser sets: triangle lists per leaf and object
    for (s = 1; s < J->nsrc; s++) {
        const C3d* m = &src[s];
        setLists[s] = calloc((size_t)(J->nleaf ? J->nleaf : 1) * (m->nobj ? m->nobj : 1), sizeof(TriList));
        for (ob = 0; ob < m->nobj && J->nleaf; ob++) {
            const C3dObj* so = &m->obj[ob];
            for (t = so->fi; t + 2 < so->fi + so->ni; t += 3) {
                const float* a; const float* b; const float* c; float x, y; int32_t o;
                if (m->idx[t] >= m->nverts || m->idx[t + 1] >= m->nverts || m->idx[t + 2] >= m->nverts) continue;
                a = m->v[m->idx[t]].pos; b = m->v[m->idx[t + 1]].pos; c = m->v[m->idx[t + 2]].pos;
                x = (a[0] + b[0] + c[0]) / 3.0f; y = (a[1] + b[1] + c[1]) / 3.0f;
                ci = (int)floorf((x + g_tile * 0.5f) / (g_tile / G)); cj = (int)floorf((y + g_tile * 0.5f) / (g_tile / G));
                if (ci < 0) ci = 0; if (ci >= G) ci = G - 1; if (cj < 0) cj = 0; if (cj >= G) cj = G - 1;
                o = owner[ci * G + cj]; if (o < 0) o = -2 - o;
                TriAdd(&setLists[s][(size_t)o * m->nobj + ob], t);
            }
        }
    }
    free(owner);
    // LODs 1.. of every leaf
    for (i = 0; i < J->nleaf; i++) {
        Leaf* L = &J->leaf[i];
        L->inf.err[0] = errOf[0]; L->inf.level[0] = (int8_t)J->level[0];
        for (l = 1; l < LODS; l++) {
            int sidx = srcOf[l]; const TriList* tl = sidx == 0 ? L->lists0 : &setLists[sidx][(size_t)i * src[sidx].nobj];
            L->inf.tris[l] = BuildChunk(&L->cd.blob[l], &src[sidx], J->tx, J->ty, l, tl, cellOf[l], dropOf[l], L->inf.min, L->inf.max);
            L->inf.err[l] = errOf[l]; L->inf.level[l] = (int8_t)(cellOf[l] > 0 ? -1 : J->level[l]);
        }
        for (ob = 0; ob < src[0].nobj; ob++) free(L->lists0[ob].t);
        free(L->lists0); L->lists0 = NULL;
        L->inf.tile_x = (int16_t)J->tx; L->inf.tile_y = (int16_t)J->ty; L->inf.cx = (uint16_t)L->gx; L->inf.cy = (uint16_t)L->gy;
        for (l = 0; l < LODS; l++) {
            L->inf.bytes[l] = (uint32_t)L->cd.blob[l].n; J->tris[l] += L->inf.tris[l]; J->bytes[l] += L->cd.blob[l].n;
            if (L->cd.blob[l].n > C3H_ARENA_SIZE) { Log("chunk %d %d %d %d lod %d too large (%zu bytes), dropped", J->tx, J->ty, L->gx, L->gy, l, L->cd.blob[l].n); free(L->cd.blob[l].p); L->cd.blob[l].p = NULL; L->cd.blob[l].n = 0; L->inf.bytes[l] = 0; }
        }
    }
    for (s = 1; s < J->nsrc; s++) { size_t k; for (k = 0; k < (size_t)(J->nleaf ? J->nleaf : 1) * (src[s].nobj ? src[s].nobj : 1); k++) free(setLists[s][k].t); free(setLists[s]); }
    J->nobj = (uint32_t)src[0].nobj; J->nverts = src[0].nverts; J->ntris = src[0].nidx / 3; J->ms = GetTickCount() - t0;
    for (s = 0; s < J->nsrc; s++) { free(src[s].obj); free(src[s].file.p); }
    {   char ch[160]; int k = 0;
        for (l = 0; l < LODS; l++) k += cellOf[l] > 0 ? _snprintf(ch + k, sizeof ch - k, "%s%.0f m clusters", l ? ", " : "", cellOf[l])
                                                       : _snprintf(ch + k, sizeof ch - k, "%sL%d", l ? ", " : "", J->level[l]);
        Log("tile %d %d: %u objects, %u vertices, %u triangles -> %u chunks (%u splits); LODs %s; %lu ms",
            J->tx, J->ty, J->nobj, J->nverts, J->ntris, J->nleaf, J->split, ch, (unsigned long)J->ms); }
}

static TileJob* g_jobs; static int g_njobs; static volatile LONG g_nextJob;
static int LoadTileCache(int j);
static DWORD WINAPI LazyWorker(LPVOID unused);
static int TexEnsure(int id, int low, char* msg);
static void TexEvict(int keep, uint64_t limit);
static void CloseH(HANDLE* h);
static void CacheHousekeeping(const char* game, const char* name);
static void CacheFolderClean(void);
static void ReadCacheSettings(const char* game);
static void ReadMemSettings(const char* dir);
static void CacheRootSet(const char* game);
static uint64_t DeleteOwnFolder(const char* dir);
static int OwnCacheFile(const char* name);
static DWORD WINAPI TileWorker(LPVOID unused) {
    (void)unused;
    for (;;) { LONG k = InterlockedIncrement(&g_nextJob) - 1; if (k >= g_njobs) return 0; ProcessTile(&g_jobs[k]); }
}

static int OpenLandscape(const char* dir, char* msg) {
    char p[MAX_PATH * 2]; Buf trn, oha, lods; uint32_t w, h; float cell; DWORD t0 = GetTickCount(); int k, nthr, hasSets = 0;
    uint64_t totTris[LODS] = {0}, totBytes[LODS] = {0};
    strncpy(g_dir, dir, sizeof g_dir - 1);
    // a new OPEN replaces everything
    { uint32_t i, l; int k;
      g_lazy = 0; while (g_busyTile >= 0 || g_aheadBusy) Sleep(50); // the background worker finishes its tile first
      for (i = 0; i < g_nchunks; i++) for (l = 0; l < LODS; l++) free(g_chunks[i].blob[l].p);
      for (i = 0; i < g_ntex; i++) free(g_texfile[i].p);
      for (k = 0; g_tileFile && k < g_njobs; k++) {
          CloseH(&g_tileFile[k]); CloseH(&g_tileFileBg[k]); CloseH(&g_tileFine[k]); CloseH(&g_tileFineBg[k]); free(g_tileTexMap[k]); }
      free(g_blobUse); free(g_tileFileBg); g_blobUse = NULL; g_tileFileBg = NULL; g_ramChunks = 0;
      free(g_tileFine); free(g_tileFineBg); free(g_tileFineMask); free((void*)g_fineState); free(g_fineWant); free(g_fineDist); free(g_tileDiskBytes); free(g_tileFineBytes);
      g_tileFine = g_tileFineBg = NULL; g_tileFineMask = NULL; g_fineState = NULL; g_fineWant = NULL; g_fineDist = NULL; g_tileDiskBytes = g_tileFineBytes = NULL;
      free(g_others); g_others = NULL; g_nothers = 0; g_diskThis = g_diskOthers = 0; g_camKnown = 0;
      EnterCriticalSection(&g_prefLock); g_npref = 0; g_prefGen++; LeaveCriticalSection(&g_prefLock);
      free(g_chunks); free(g_info); free(g_tex); free(g_texfile); free(g_texDrop); free(g_texLast); free(g_texHash);
      g_chunks = NULL; g_info = NULL; g_tex = NULL; g_texfile = NULL; g_texDrop = NULL; g_texLast = NULL; g_texHash = NULL;
      g_nchunks = g_ntex = g_texCap = g_texHashCap = 0; g_texCacheBytes = 0;
      free((void*)g_tileState); free(g_tileUse); free(g_tileReq); free(g_tileDist); free(g_tileBytes); free(g_tileFirstExtra); free(g_tileNExtra);
      free(g_tileSent); free(g_tileFile); free(g_tileTexMap); free(g_tileNTex); free(g_slotTile); free(g_off);
      g_tileState = NULL; g_tileUse = g_tileReq = NULL; g_tileDist = NULL; g_tileBytes = NULL; g_tileFirstExtra = g_tileNExtra = NULL; g_tileSent = NULL;
      g_tileFile = NULL; g_tileTexMap = NULL; g_tileNTex = NULL; g_slotTile = NULL; g_off = NULL;
      g_lazyBytes = 0; g_tilesRead = g_tilesDropped = g_tilesCached = 0; g_nbase = g_cap = g_nextExtra = 0; g_cacheDir[0] = 0; }
    { const char* nm = strrchr(dir, '\\'); nm = nm ? nm + 1 : dir;
      _snprintf(p, sizeof p, "%s\\%s.trn", dir, nm); trn = ReadFileAll(p);
      if (trn.n < 12) { sprintf(msg, "cannot read %s", p); return -1; }
      memcpy(&w, trn.p, 4); memcpy(&h, trn.p + 4, 4); memcpy(&cell, trn.p + 8, 4); free(trn.p);
      g_tx = w / 64; g_ty = h / 64; g_tile = 64.0f * cell;
      _snprintf(p, sizeof p, "%s\\%s.oha", dir, nm); oha = ReadFileAll(p);
      _snprintf(p, sizeof p, "%s\\Autogen\\lods.txt", dir); lods = ReadFileAll(p); }
    if (!oha.p) { free(lods.p); sprintf(msg, "no .oha: no autogen"); g_nchunks = 0; return 0; }
    oha.p[oha.n] = 0;
    free(g_jobs); g_jobs = NULL; g_njobs = 0;
    {   char* line = strtok((char*)oha.p, "\r\n");
        for (; line; line = strtok(NULL, "\r\n")) {
            int key, tx, ty; char val[64] = ""; TileJob* J;
            if (sscanf(line, "%d %63s", &key, val) < 2 || !val[0]) continue;
            tx = key / 1000; ty = key % 1000;
            g_jobs = realloc(g_jobs, (g_njobs + 1) * sizeof *g_jobs); J = &g_jobs[g_njobs++]; memset(J, 0, sizeof *J);
            J->tx = tx; J->ty = ty; J->nsrc = 1;
            _snprintf(p, sizeof p, "%s\\Autogen\\o%03d%03d.c3d", dir, tx, ty);
            if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) _snprintf(J->file[0], 64, "o%03d%03d.c3d", tx, ty);
            else _snprintf(J->file[0], 64, "o%02d%02d.c3d", tx, ty);
        }
    }
    free(oha.p);
    if (lods.p) {   // "XXYY level file" (or XXXYYY), finest first per tile; the first entry replaces the default full-detail file
        char* line; lods.p[lods.n] = 0;
        for (line = strtok((char*)lods.p, "\r\n"); line; line = strtok(NULL, "\r\n")) {
            char tile[16], file[64]; int lev, tx, ty, j; size_t tl;
            if (line[0] == '#' || sscanf(line, "%15s %d %63s", tile, &lev, file) != 3) continue;
            tl = strlen(tile);
            if (tl == 4) { tx = (tile[0] - '0') * 10 + tile[1] - '0'; ty = atoi(tile + 2); }
            else if (tl == 6) { tx = (tile[0] - '0') * 100 + (tile[1] - '0') * 10 + tile[2] - '0'; ty = atoi(tile + 3); }
            else continue;
            for (j = 0; j < g_njobs; j++) if (g_jobs[j].tx == tx && g_jobs[j].ty == ty) {
                TileJob* J = &g_jobs[j];
                if (!_stricmp(file, J->file[0])) { J->level[0] = lev; break; }
                if (J->nsrc < LODS) { strncpy(J->file[J->nsrc], file, 63); J->level[J->nsrc] = lev; J->nsrc++; hasSets++; }
                break;
            }
        }
        free(lods.p);
    }
    ReadMemSettings(dir);
    if (g_njobs > LAZY_TILES) {   // big landscape: slots only, tiles are read on demand (LazyWorker / ReadTile) or come from their cache files
        uint32_t per = g_cpt * g_cpt, s2, extra, ntexf, cached = 0; float cs = g_tile / g_cpt; MEMORYSTATUSEX ms; static HANDLE worker;
        g_nbase = (uint32_t)g_njobs * per;
        extra = 256u * (uint32_t)g_njobs; if (extra < 4096) extra = 4096; if (extra > 65536) extra = 65536;   // pieces of split chunks
        g_cap = g_nbase + extra; g_nextExtra = g_nbase; g_nchunks = g_cap;
        g_info = calloc(g_cap + 1, sizeof *g_info); g_chunks = calloc(g_cap + 1, sizeof *g_chunks);
        g_slotTile = malloc(((size_t)g_cap + 1) * 4); memset(g_slotTile, 0xff, ((size_t)g_cap + 1) * 4); g_off = calloc((size_t)(g_cap + 1) * LODS, 8);
        g_tileState = calloc((size_t)g_njobs + 1, sizeof *g_tileState); g_tileUse = calloc((size_t)g_njobs + 1, sizeof *g_tileUse);
        g_tileReq = calloc((size_t)g_njobs + 1, sizeof *g_tileReq); g_tileDist = calloc((size_t)g_njobs + 1, sizeof *g_tileDist);
        g_tileBytes = calloc((size_t)g_njobs + 1, sizeof *g_tileBytes); g_tileSent = calloc((size_t)g_njobs + 1, 1);
        g_tileFirstExtra = malloc(((size_t)g_njobs + 1) * 4); memset(g_tileFirstExtra, 0xff, ((size_t)g_njobs + 1) * 4); g_tileNExtra = calloc((size_t)g_njobs + 1, 4);
        g_blobUse = calloc((size_t)(g_cap + 1) * LODS, sizeof *g_blobUse); g_tileFileBg = calloc((size_t)g_njobs + 1, sizeof *g_tileFileBg);
        g_tileFine = calloc((size_t)g_njobs + 1, sizeof *g_tileFine); g_tileFineBg = calloc((size_t)g_njobs + 1, sizeof *g_tileFineBg);
        g_tileFineMask = calloc((size_t)g_njobs + 1, 4); g_fineState = calloc((size_t)g_njobs + 1, sizeof *g_fineState);
        g_fineWant = calloc((size_t)g_njobs + 1, sizeof *g_fineWant); g_fineDist = calloc((size_t)g_njobs + 1, sizeof *g_fineDist);
        g_tileDiskBytes = calloc((size_t)g_njobs + 1, 8); g_tileFineBytes = calloc((size_t)g_njobs + 1, 8);
        g_tileFile = calloc((size_t)g_njobs + 1, sizeof *g_tileFile); g_tileTexMap = calloc((size_t)g_njobs + 1, sizeof *g_tileTexMap); g_tileNTex = calloc((size_t)g_njobs + 1, 4);
        // texture ids: as many as there are texture files (the mod reserves this many), plus spare
        _snprintf(p, sizeof p, "%s\\Autogen", dir); ntexf = CountTextureFiles(p, 0);
        TexArrays(ntexf + 1024 > 4096 ? ntexf + 1024 : 4096);
        // memory for tiles without a cache file: an eighth of the RAM, 1..4 GB
        ms.dwLength = sizeof ms; GlobalMemoryStatusEx(&ms);
        g_lazyBudget = ms.ullTotalPhys / 8; if (g_lazyBudget < (1ull << 30)) g_lazyBudget = 1ull << 30; if (g_lazyBudget > (4ull << 30)) g_lazyBudget = 4ull << 30;
        // the input files of every tile (size, time), for the cache file check
        for (k = 0; k < g_njobs; k++) {
            TileJob* J = &g_jobs[k]; int s; WIN32_FILE_ATTRIBUTE_DATA fa;
            J->nsrc0 = J->nsrc;
            for (s = 0; s < J->nsrc; s++) {
                _snprintf(p, sizeof p, "%s\\Autogen\\%s", dir, J->file[s]);
                if (GetFileAttributesExA(p, GetFileExInfoStandard, &fa)) {
                    J->srcSize[s] = ((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
                    J->srcTime[s] = ((uint64_t)fa.ftLastWriteTime.dwHighDateTime << 32) | fa.ftLastWriteTime.dwLowDateTime;
                }
            }
        }
        // cache folder: <root>\<landscape>, root = <cache_dir>\agcache or <game>\postfx\agcache (the game is two levels above the landscape)
        {   char game[MAX_PATH], *s1; const char* nm = strrchr(dir, '\\'); nm = nm ? nm + 1 : dir;
            strncpy(game, dir, sizeof game - 1); game[sizeof game - 1] = 0;
            if ((s1 = strrchr(game, '\\')) != NULL) { *s1 = 0; if ((s1 = strrchr(game, '\\')) != NULL) *s1 = 0; }
            strncpy(g_gameDir, game, sizeof g_gameDir - 1);
            _snprintf(p, sizeof p, "%s\\postfx", game); CreateDirectoryA(p, NULL);
            ReadCacheSettings(game);
            CacheRootSet(game);                                   // (a cache that moved elsewhere is deleted at its old place)
            _snprintf(g_cacheDir, sizeof g_cacheDir, "%s\\%s", g_cacheRoot, nm); CreateDirectoryA(g_cacheDir, NULL);
            if (GetFileAttributesA(g_cacheDir) == INVALID_FILE_ATTRIBUTES) { Log("cannot create %s: no cache files", g_cacheDir); g_cacheDir[0] = 0; }
            else CacheHousekeeping(game, nm); }                   // other landscapes' caches (sizes, gone ones deleted)
        for (k = 0; k < g_njobs; k++) for (s2 = 0; s2 < per; s2++) {
            const TileJob* J = &g_jobs[k]; C3hChunkInfo* in = &g_info[(size_t)k * per + s2]; int ci = (int)(s2 / g_cpt), cj = (int)(s2 % g_cpt), l; float cell = 0;
            g_slotTile[(size_t)k * per + s2] = (uint32_t)k;
            in->tile_x = (int16_t)J->tx; in->tile_y = (int16_t)J->ty; in->cx = (uint16_t)(ci << SPLIT_DEPTH); in->cy = (uint16_t)(cj << SPLIT_DEPTH);
            in->min[0] = -g_tile * 0.5f + ci * cs; in->min[1] = -g_tile * 0.5f + cj * cs; in->min[2] = -1000.0f;   // height unknown until read
            in->max[0] = in->min[0] + cs; in->max[1] = in->min[1] + cs; in->max[2] = 9000.0f;
            for (l = 0; l < LODS; l++) {                         // the LOD chain ProcessTile will build (sets, then clustering)
                in->bytes[l] = 1;                                // not known yet: "probably there", the answer may be "empty"
                if (l < J->nsrc) { in->level[l] = (int8_t)J->level[l]; in->err[l] = LevelError(J->level[l]); }
                else { cell = cell > 0 ? cell * 3.0f : (4.0f * in->err[l - 1] > 8.0f ? 4.0f * in->err[l - 1] : 8.0f); in->level[l] = -1; in->err[l] = cell * 0.5f; }
            }
        }
        g_lazy = 1;
        for (k = 0; k < g_njobs; k++) cached += (uint32_t)LoadTileCache(k);   // tiles cut in an earlier flight: known at once
        if (g_cacheDir[0]) CacheFolderClean();                    // files of this landscape that belong to no tile (any more)
        if (!worker) worker = CreateThread(NULL, 0, LazyWorker, NULL, 0, NULL);
        snprintf(msg, 500, "%d tiles: read on demand (%u base chunk slots, %u in all, %u used; %d detail sets; %u texture files, %u ids reserved); "
                     "%u tiles from cache files in %s (%.1f GB, other landscapes %.1f GB in %d folders; fine parts deleted beyond %.0f km, all beyond %.0f km, "
                     "at most %.0f GB, at least %.0f GB free); memory for tiles without one %llu MB; %lu ms",
                g_njobs, g_nbase, g_cap, g_nextExtra, hasSets, ntexf, g_texCap, cached, g_cacheDir[0] ? g_cacheDir : "(none)",
                g_diskThis / 1073741824.0, g_diskOthers / 1073741824.0, g_nothers, g_fineKm, g_keepKm, g_capGb, g_minFreeGb,
                (unsigned long long)(g_lazyBudget >> 20), (unsigned long)(GetTickCount() - t0));
        return 0;
    }
    {   SYSTEM_INFO si; HANDLE th[8]; GetSystemInfo(&si);
        nthr = (int)si.dwNumberOfProcessors; if (nthr > 4) nthr = 4; if (nthr > g_njobs) nthr = g_njobs; if (nthr < 1) nthr = 1;
        g_nextJob = 0;
        for (k = 0; k < nthr; k++) th[k] = CreateThread(NULL, 0, TileWorker, NULL, 0, NULL);
        WaitForMultipleObjects((DWORD)nthr, th, TRUE, INFINITE);
        for (k = 0; k < nthr; k++) CloseHandle(th[k]); }
    for (k = 0; k < g_njobs; k++) {   // results in tile order
        TileJob* J = &g_jobs[k]; uint32_t i; int l;
        g_info = realloc(g_info, (g_nchunks + J->nleaf + 1) * sizeof *g_info); g_chunks = realloc(g_chunks, (g_nchunks + J->nleaf + 1) * sizeof *g_chunks);
        for (i = 0; i < J->nleaf; i++) { g_info[g_nchunks] = J->leaf[i].inf; g_chunks[g_nchunks] = J->leaf[i].cd; g_nchunks++; }
        for (l = 0; l < LODS; l++) { totTris[l] += J->tris[l]; totBytes[l] += J->bytes[l]; }
        free(J->leaf);
    }
    sprintf(msg, "%u chunks, %u textures, %d detail sets, %d threads; triangles %llu / %llu / %llu / %llu; MB %llu / %llu / %llu / %llu; %lu ms",
            g_nchunks, g_ntex, hasSets, nthr,
            (unsigned long long)totTris[0], (unsigned long long)totTris[1], (unsigned long long)totTris[2], (unsigned long long)totTris[3],
            (unsigned long long)(totBytes[0] >> 20), (unsigned long long)(totBytes[1] >> 20), (unsigned long long)(totBytes[2] >> 20), (unsigned long long)(totBytes[3] >> 20),
            (unsigned long)(GetTickCount() - t0));
    return 0;
}

// ---- big landscapes: slots, cache files, background reading ----------------------------------------------------
// A cut tile is kept in two cache files in g_cacheDir: tXXXYYY.c3hc = CacheHead, CacheLeaf[nleaf] (chunk infos, offsets of the coarse
// answers), CacheTex[ntex] (the textures all of the tile's answers use: their texture fields hold indices into this table, mapped to
// the session's ids when served), then the coarse answers; tXXXYYY.fine = FineHead, uint64 off[nleaf * LODS], then the fine answers.
// Fine = the LODs of 3D-tiles level 19 and finer (and full detail of unknown level): about 90 % of the bytes, shown only within a few
// km. While flying, the fine file of a tile more than g_fineKm from the camera is deleted, both files beyond g_keepKm; when the camera
// comes back the tile is cut again (the same chunks in the same slots). Last resorts: at most g_capGb for all landscapes together and
// at least g_minFreeGb free on the disk (other landscapes, least recently flown first, then the tiles farthest from the camera go).
#define CACHE_MAGIC   0x43483343u                                 // 'C3HC'
#define FINE_MAGIC    0x46483343u                                 // 'C3HF'
#define CACHE_VERSION 2u
typedef struct { uint32_t magic, version, nsrc, nleaf, ntex, lods, splitDepth, cpt, fineMask, pad; uint64_t srcSize[LODS], srcTime[LODS]; } CacheHead;
typedef struct { C3hChunkInfo inf; uint32_t span, pad; uint64_t off[LODS]; } CacheLeaf;
typedef struct { char name[260]; uint8_t drop[LODS]; } CacheTex;
typedef struct { uint32_t magic, version, nleaf, fineMask; uint64_t srcSize[LODS], srcTime[LODS]; } FineHead;   // then uint64_t off[nleaf * LODS]

static void CachePath(char* p, size_t n, int j) { _snprintf(p, n, "%s\\t%03d%03d.c3hc", g_cacheDir, g_jobs[j].tx, g_jobs[j].ty); }
static void FinePath(char* p, size_t n, int j) { _snprintf(p, n, "%s\\t%03d%03d.fine", g_cacheDir, g_jobs[j].tx, g_jobs[j].ty); }
static uint32_t FineMaskOf(const C3hChunkInfo* in) { uint32_t m = 0; int l; for (l = 0; l < LODS; l++) if (in->level[l] >= 19 || in->level[l] == 0) m |= 1u << l; return m; }
static int IsFine(int j, int l) { return (int)((g_tileFineMask[j] >> l) & 1); }
static uint64_t FileSize(HANDLE h) { LARGE_INTEGER s; return GetFileSizeEx(h, &s) ? (uint64_t)s.QuadPart : 0; }
static HANDLE OpenRead(const char* p, int low) {
    HANDLE h = CreateFileA(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_RANDOM_ACCESS, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    if (low) LowIoPriority(h);
    return h;
}
static HANDLE CreateTmp(const char* p) {
    HANDLE h = CreateFileA(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    LowIoPriority(h);
    return h;
}
static void CloseH(HANDLE* h) { if (*h) { CloseHandle(*h); *h = NULL; } }
static volatile int g_writingTile = -1;                          // the tile whose cache files the worker is writing (never evicted meanwhile)
static double TileDist(int j) {                                   // camera to the tile's square (2D, metres)
    double T = g_tile, x0 = g_jobs[j].tx * T, y0 = g_jobs[j].ty * T, dx = 0, dy = 0, cx = g_camX, cy = g_camY;
    if (cx < x0) dx = x0 - cx; else if (cx > x0 + T) dx = cx - x0 - T;
    if (cy < y0) dy = y0 - cy; else if (cy > y0 + T) dy = cy - y0 - T;
    return sqrt(dx * dx + dy * dy);
}

// Slots for the leaves of tile j (under g_tileLock): a leaf of a whole base chunk keeps its base slot, the pieces of a split one get
// extra slots. The same tile always gives the same leaves, so a tile read again (or loaded from its cache) gets the same slots.
static void AssignSlots(int j, const C3hChunkInfo* inf, const uint32_t* span, uint32_t n, uint32_t* slot) {
    uint32_t per = g_cpt * g_cpt, i, nx = 0, e = 0;
    for (i = 0; i < n; i++) if (span[i] != (1u << SPLIT_DEPTH)) nx++;
    if (g_tileFirstExtra[j] == NO_SLOT) {
        if (g_nextExtra + nx <= g_cap) { g_tileFirstExtra[j] = g_nextExtra; g_tileNExtra[j] = nx; g_nextExtra += nx; }
        else { g_tileFirstExtra[j] = NO_SLOT - 1; g_tileNExtra[j] = 0; Log("tile %d %d: no free slots for %u pieces (%u in all): dense parts dropped", g_jobs[j].tx, g_jobs[j].ty, nx, g_cap); }
    }
    for (i = 0; i < n; i++) {
        if (span[i] == (1u << SPLIT_DEPTH)) slot[i] = (uint32_t)j * per + (uint32_t)(inf[i].cx >> SPLIT_DEPTH) * g_cpt + (uint32_t)(inf[i].cy >> SPLIT_DEPTH);
        else slot[i] = e < g_tileNExtra[j] ? g_tileFirstExtra[j] + e++ : NO_SLOT;
        if (slot[i] != NO_SLOT && slot[i] < g_cap) g_slotTile[slot[i]] = (uint32_t)j; else slot[i] = NO_SLOT;
    }
    for (i = (uint32_t)j * per; i < ((uint32_t)j + 1) * per; i++) { memset(g_info[i].bytes, 0, sizeof g_info[i].bytes); memset(g_info[i].tris, 0, sizeof g_info[i].tris); }
}
// all slots of tile j: base slots, then its extra slots
static uint32_t TileSlots(int j, uint32_t* out) {
    uint32_t per = g_cpt * g_cpt, n = 0, s;
    for (s = (uint32_t)j * per; s < ((uint32_t)j + 1) * per; s++) out[n++] = s;
    if (g_tileFirstExtra[j] < NO_SLOT - 1) for (s = g_tileFirstExtra[j]; s < g_tileFirstExtra[j] + g_tileNExtra[j]; s++) out[n++] = s;
    return n;
}
static uint32_t* TileSlotBuf(int j) { return malloc(((size_t)g_cpt * g_cpt + g_tileNExtra[j] + 1) * 4); }
// lets go of the answer in memory of slot s, LOD l (under g_tileLock). With a copy in a cache file it was a cache entry, else the only copy.
static void BlobFree(uint32_t s, int l) {
    Buf* b = &g_chunks[s].blob[l]; uint32_t j = g_slotTile[s];
    if (!b->p) return;
    if (g_off[(size_t)s * LODS + l]) g_ramChunks -= b->n; else { g_lazyBytes -= b->n; if (j != NO_SLOT) g_tileBytes[j] -= b->n; }
    free(b->p); b->p = NULL; b->n = 0;
}

// Deletes tile j's fine cache file (all = 0) or both files (all = 1) and lets go of those answers in memory (worker thread). The tile is
// cut again when the camera comes back (all: the whole tile; else only its fine part is missing, the coarse part is still served).
static void DeleteTileCache(int j, int all, double dist) {
    char p[MAX_PATH * 2]; uint32_t* sl = TileSlotBuf(j); uint32_t n, i; int l; uint64_t freed = 0;
    EnterCriticalSection(&g_tileLock);
    n = TileSlots(j, sl);
    for (i = 0; i < n; i++) for (l = 0; l < LODS; l++) if (all || IsFine(j, l)) { BlobFree(sl[i], l); g_off[(size_t)sl[i] * LODS + l] = 0; }
    if (g_tileFine[j] || g_tileFineBytes[j]) {
        CloseH(&g_tileFine[j]); CloseH(&g_tileFineBg[j]); FinePath(p, sizeof p, j); DeleteFileA(p);
        freed += g_tileFineBytes[j]; g_diskThis -= g_tileFineBytes[j]; g_tileFineBytes[j] = 0;
    }
    g_fineState[j] = 0;
    if (all) {
        CloseH(&g_tileFile[j]); CloseH(&g_tileFileBg[j]); CachePath(p, sizeof p, j); DeleteFileA(p);
        freed += g_tileDiskBytes[j]; g_diskThis -= g_tileDiskBytes[j]; g_tileDiskBytes[j] = 0;
        free(g_tileTexMap[j]); g_tileTexMap[j] = NULL; g_tileNTex[j] = 0; g_tileState[j] = 0;
    }
    LeaveCriticalSection(&g_tileLock);
    free(sl);
    if (all) g_delAll++; else g_delFine++;
    Log("tile %d %d: %s deleted (%.0f MB; %.1f km from the camera)", g_jobs[j].tx, g_jobs[j].ty, all ? "cache files" : "fine cache file", freed / 1048576.0, dist / 1000.0);
}

// Disk room for new cache files: at most g_capGb for all landscapes, at least g_minFreeGb free. Makes room if it can (worker thread):
// first the other landscapes (least recently flown first), then the tiles of this one farthest from the camera, never one in view.
static int EvictOtherLandscape(void) {
    int i, best = -1; char p[MAX_PATH * 2]; uint64_t bytes;
    for (i = 0; i < g_nothers; i++) if (best < 0 || CompareFileTime(&g_others[i].used, &g_others[best].used) < 0) best = i;
    if (best < 0) return 0;
    _snprintf(p, sizeof p, "%s\\%s", g_cacheRoot, g_others[best].name);
    bytes = DeleteOwnFolder(p);
    Log("disk: cache of landscape %s deleted (%.0f MB, least recently flown) to stay within the limits", g_others[best].name, bytes / 1048576.0);
    g_diskOthers -= g_others[best].bytes; g_delOther++;
    g_others[best] = g_others[--g_nothers];
    return 1;
}
static int EvictFarthestTile(void) {
    int j, best = -1; double bd = g_needR + 5000.0;               // never a tile within the view range (plus a margin)
    if (!g_camKnown) return 0;
    for (j = 0; j < g_njobs; j++) if (j != g_writingTile && g_tileState[j] == 2 && g_fineState[j] != 3 && (g_tileFile[j] || g_tileFine[j])) { double d = TileDist(j); if (d > bd) { bd = d; best = j; } }
    if (best < 0) return 0;
    DeleteTileCache(best, !g_tileFine[best], bd);                 // the fine part first
    return 1;
}
static int DiskRoom(uint64_t need) {
    for (;;) {
        ULARGE_INTEGER fr; uint64_t freeB = GetDiskFreeSpaceExA(g_cacheDir, &fr, NULL, NULL) ? fr.QuadPart : ~0ull;
        uint64_t cap = (uint64_t)((double)g_capGb * 1073741824.0), floorB = (uint64_t)((double)g_minFreeGb * 1073741824.0);
        if (g_diskThis + g_diskOthers + need <= cap && freeB >= floorB + need) return 1;
        if (EvictOtherLandscape() || EvictFarthestTile()) continue;
        {   static int nl; if (nl++ < 10) Log("disk: no room for %.0f MB of cache files (cache %.0f MB of at most %.0f GB, %.0f MB free of at least %.0f GB): kept in memory only",
                                               need / 1048576.0, (g_diskThis + g_diskOthers) / 1048576.0, g_capGb, freeB / 1048576.0, g_minFreeGb); }
        return 0;
    }
}

// Writes the answers of the LODs in lodMask (texture fields as cache indices through loc) to h.
static int WriteBlobs(HANDLE h, const Leaf* lf, uint32_t n, uint32_t lodMask, const int32_t* loc, uint8_t** buf, size_t* cap) {
    uint32_t i, l, k; DWORD w;
    for (i = 0; i < n; i++) for (l = 0; l < LODS; l++) if (((lodMask >> l) & 1) && lf[i].cd.blob[l].n) {
        size_t sz = lf[i].cd.blob[l].n; C3hChunk* c; C3hPart* pt;
        if (sz > *cap) { free(*buf); *cap = sz; if (!(*buf = malloc(sz))) { *cap = 0; return 0; } }
        memcpy(*buf, lf[i].cd.blob[l].p, sz); c = (C3hChunk*)*buf; pt = (C3hPart*)(c + 1);
        for (k = 0; k < c->n_parts; k++) if (pt[k].texture >= 0) pt[k].texture = (uint32_t)pt[k].texture < g_texCap ? loc[pt[k].texture] : -1;
        if (!WriteFile(h, *buf, (DWORD)sz, &w, NULL) || w != sz) return 0;
    }
    return 1;
}

// The cache settings (cache_* in <game>\postfx\agstream.txt), read at OPEN. cache_dir is a folder path (rest of the line, without a
// trailing "# comment" or quotes); empty = <game>\postfx.
static void ReadCacheSettings(const char* game) {
    char p[MAX_PATH * 2], line[600]; FILE* f;
    g_cacheDirCfg[0] = 0;
    _snprintf(p, sizeof p, "%s\\postfx\\agstream.txt", game);
    if (!(f = fopen(p, "r"))) return;
    while (fgets(line, sizeof line, f)) {
        char k[32]; float v;
        if (line[0] == '#') continue;
        if (!_strnicmp(line, "cache_dir", 9) && (line[9] == ' ' || line[9] == '\t' || line[9] == '\r' || line[9] == '\n' || !line[9])) {
            char* s = line + 9; char* h; size_t n;
            while (*s == ' ' || *s == '\t') s++;
            if (*s == '#') *s = 0;
            if ((h = strstr(s, " #")) != NULL) *h = 0;
            if ((h = strstr(s, "\t#")) != NULL) *h = 0;
            s[strcspn(s, "\r\n")] = 0;
            n = strlen(s); while (n && (s[n - 1] == ' ' || s[n - 1] == '\t')) s[--n] = 0;
            if (n >= 2 && s[0] == '"' && s[n - 1] == '"') { s[n - 1] = 0; s++; n -= 2; }
            while (n > 3 && (s[n - 1] == '\\' || s[n - 1] == '/')) s[--n] = 0;      // (keeps "E:\")
            strncpy(g_cacheDirCfg, s, sizeof g_cacheDirCfg - 1); g_cacheDirCfg[sizeof g_cacheDirCfg - 1] = 0;
            continue;
        }
        if (sscanf(line, "%31s %f", k, &v) != 2) continue;
        if (!_stricmp(k, "cache_fine_km") && v > 0) g_fineKm = v;
        else if (!_stricmp(k, "cache_keep_km") && v > 0) g_keepKm = v;
        else if (!_stricmp(k, "cache_gb") && v > 0) g_capGb = v;
        else if (!_stricmp(k, "cache_min_free_gb") && v >= 0) g_minFreeGb = v;
    }
    fclose(f);
}
// The memory settings (mem_* in <game>\postfx\agstream.txt), read at every OPEN (dir = the landscape folder, the game two above).
static void ReadMemSettings(const char* dir) {
    char game[MAX_PATH], p[MAX_PATH * 2], line[600], *s1; FILE* f;
    g_memKeepGb = 4.0f; g_memMaxGb = 0.0f;                       // (a line taken out of the file: back to the default)
    strncpy(game, dir, sizeof game - 1); game[sizeof game - 1] = 0;
    if ((s1 = strrchr(game, '\\')) != NULL) { *s1 = 0; if ((s1 = strrchr(game, '\\')) != NULL) *s1 = 0; }
    _snprintf(p, sizeof p, "%s\\postfx\\agstream.txt", game);
    if ((f = fopen(p, "r")) != NULL) {
        while (fgets(line, sizeof line, f)) {
            char k[32]; float v;
            if (line[0] == '#' || sscanf(line, "%31s %f", k, &v) != 2) continue;
            if (!_stricmp(k, "mem_keep_gb") && v >= 0) g_memKeepGb = v;
            else if (!_stricmp(k, "mem_max_gb") && v >= 0) g_memMaxGb = v;
        }
        fclose(f);
    }
    MemSettings();
    Log("memory: keeps %llu MB available for the game, Windows and other programs; holds at most %llu MB (mem_keep_gb %.1f, mem_max_gb %.1f)",
        (unsigned long long)(g_ramReserve >> 20), (unsigned long long)(g_ramCap >> 20), g_memKeepGb, g_memMaxGb);
}
// creates every missing folder of path; 1 = it is a folder now
static int MakeDirs(const char* path) {
    char p[MAX_PATH * 2]; size_t i, n; DWORD a;
    strncpy(p, path, sizeof p - 1); p[sizeof p - 1] = 0; n = strlen(p);
    for (i = 3; i <= n; i++) if (p[i] == '\\' || p[i] == '/' || !p[i]) { char c = p[i]; p[i] = 0; CreateDirectoryA(p, NULL); p[i] = c; }
    a = GetFileAttributesA(path);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
// Only the helper's own files are ever deleted: cache files, their temporary files and the "lastused" mark.
static int OwnCacheFile(const char* name) {
    const char* e = strrchr(name, '.');
    return !_stricmp(name, "lastused") || (e && (!_stricmp(e, ".c3hc") || !_stricmp(e, ".fine") || !_stricmp(e, ".tmp")));
}
// Deletes the helper's files in folder dir, then the folder if it is empty now; returns the bytes deleted.
static uint64_t DeleteOwnFolder(const char* dir) {
    char p[MAX_PATH * 2]; WIN32_FIND_DATAA fd; HANDLE h; uint64_t bytes = 0;
    _snprintf(p, sizeof p, "%s\\*", dir);
    if ((h = FindFirstFileA(p, &fd)) != INVALID_HANDLE_VALUE) {
        do if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && OwnCacheFile(fd.cFileName)) {
            _snprintf(p, sizeof p, "%s\\%s", dir, fd.cFileName);
            if (DeleteFileA(p)) bytes += ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryA(dir);
    return bytes;
}
// The cache root: <cache_dir>\agcache, or <game>\postfx\agcache. Where it was last time is in <game>\postfx\agcache_location.txt:
// when it moved, the old one is deleted (only landscape folders the helper made, with their "lastused" mark).
static void CacheRootSet(const char* game) {
    char def[MAX_PATH], locf[MAX_PATH], old[MAX_PATH] = ""; FILE* f;
    _snprintf(def, sizeof def, "%s\\postfx\\agcache", game);
    if (g_cacheDirCfg[0]) {
        _snprintf(g_cacheRoot, sizeof g_cacheRoot, "%s\\agcache", g_cacheDirCfg);
        if (!MakeDirs(g_cacheRoot)) { Log("cache_dir %s: cannot create %s, the cache stays in %s", g_cacheDirCfg, g_cacheRoot, def); strcpy(g_cacheRoot, def); }
    } else strcpy(g_cacheRoot, def);
    MakeDirs(g_cacheRoot);
    _snprintf(locf, sizeof locf, "%s\\postfx\\agcache_location.txt", game);
    if ((f = fopen(locf, "r")) != NULL) { if (fgets(old, sizeof old, f)) old[strcspn(old, "\r\n")] = 0; fclose(f); }
    else if (_stricmp(g_cacheRoot, def)) strcpy(old, def);               // no file yet: the cache was in the default place
    if (old[0] && _stricmp(old, g_cacheRoot) && strlen(old) > 8 && !_stricmp(old + strlen(old) - 8, "\\agcache")) {
        char p[MAX_PATH * 2], q[MAX_PATH * 2]; WIN32_FIND_DATAA fd; HANDLE h; uint64_t bytes = 0;
        _snprintf(p, sizeof p, "%s\\*", old);
        if ((h = FindFirstFileA(p, &fd)) != INVALID_HANDLE_VALUE) {
            do if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != '.') {
                _snprintf(q, sizeof q, "%s\\%s\\lastused", old, fd.cFileName);
                if (GetFileAttributesA(q) == INVALID_FILE_ATTRIBUTES) continue;       // not one of ours
                _snprintf(q, sizeof q, "%s\\%s", old, fd.cFileName); bytes += DeleteOwnFolder(q);
            } while (FindNextFileA(h, &fd));
            FindClose(h);
        }
        RemoveDirectoryA(old);
        Log("cache moved from %s to %s: the old one was deleted (%.0f MB)", old, g_cacheRoot, bytes / 1048576.0);
    }
    if ((f = fopen(locf, "w")) != NULL) { fprintf(f, "%s\n", g_cacheRoot); fclose(f); }
}
// OPEN: the other landscapes' cache folders in the root: deleted when the landscape is gone, else counted (size, when last flown:
// their "lastused" mark); this landscape is marked as flown now. Folders without the mark are not ours and are left alone.
static void CacheHousekeeping(const char* game, const char* name) {
    char p[MAX_PATH * 2], q[MAX_PATH * 2]; WIN32_FIND_DATAA fd, fd2; HANDLE h, h2;
    _snprintf(p, sizeof p, "%s\\lastused", g_cacheDir);
    {   HANDLE t = CreateFileA(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL); if (t != INVALID_HANDLE_VALUE) CloseHandle(t); }
    _snprintf(p, sizeof p, "%s\\*", g_cacheRoot);
    if ((h = FindFirstFileA(p, &fd)) == INVALID_HANDLE_VALUE) return;
    do {
        OtherLs o; int gone;
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == '.' || !_stricmp(fd.cFileName, name)) continue;
        _snprintf(q, sizeof q, "%s\\%s\\lastused", g_cacheRoot, fd.cFileName);
        if (GetFileAttributesA(q) == INVALID_FILE_ATTRIBUTES) continue;                // not one of ours
        _snprintf(q, sizeof q, "%s\\Landscapes\\%s", game, fd.cFileName);
        gone = GetFileAttributesA(q) == INVALID_FILE_ATTRIBUTES;
        _snprintf(q, sizeof q, "%s\\%s", g_cacheRoot, fd.cFileName);
        if (gone) { double mb = DeleteOwnFolder(q) / 1048576.0; Log("cache of landscape %s deleted: the landscape is gone (%.0f MB)", fd.cFileName, mb); g_delOther++; continue; }
        memset(&o, 0, sizeof o); strncpy(o.name, fd.cFileName, sizeof o.name - 1); o.used = fd.ftLastWriteTime;
        _snprintf(q, sizeof q, "%s\\%s\\*", g_cacheRoot, fd.cFileName);
        if ((h2 = FindFirstFileA(q, &fd2)) != INVALID_HANDLE_VALUE) {
            do if (!(fd2.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && OwnCacheFile(fd2.cFileName)) {
                o.bytes += ((uint64_t)fd2.nFileSizeHigh << 32) | fd2.nFileSizeLow;
                if (!_stricmp(fd2.cFileName, "lastused")) o.used = fd2.ftLastWriteTime;
            } while (FindNextFileA(h2, &fd2));
            FindClose(h2);
        }
        g_others = realloc(g_others, ((size_t)g_nothers + 1) * sizeof *g_others); g_others[g_nothers++] = o; g_diskOthers += o.bytes;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}
// OPEN, after the cache files were loaded: every file of this landscape's folder that belongs to no loaded tile goes (left-over
// temporary files, tiles the landscape does not have any more, fine parts without their coarse part).
static void CacheFolderClean(void) {
    char p[MAX_PATH * 2]; WIN32_FIND_DATAA fd; HANDLE h; unsigned n = 0; uint64_t bytes = 0;
    _snprintf(p, sizeof p, "%s\\*", g_cacheDir);
    if ((h = FindFirstFileA(p, &fd)) == INVALID_HANDLE_VALUE) return;
    do {
        int tx, ty, k, keep = 0; char ext[16] = "";
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (!_stricmp(fd.cFileName, "lastused") || !OwnCacheFile(fd.cFileName)) continue;   // (other files are never touched)
        if (sscanf(fd.cFileName, "t%3d%3d.%15s", &tx, &ty, ext) == 3 && (!_stricmp(ext, "c3hc") || !_stricmp(ext, "fine")))
            for (k = 0; k < g_njobs; k++) if (g_jobs[k].tx == tx && g_jobs[k].ty == ty) { keep = !_stricmp(ext, "c3hc") ? g_tileFile[k] != NULL : g_tileFine[k] != NULL; break; }
        if (keep) continue;
        _snprintf(p, sizeof p, "%s\\%s", g_cacheDir, fd.cFileName);
        if (DeleteFileA(p)) { n++; bytes += ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow; }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    if (n) Log("cache: %u left-over files deleted (%.0f MB)", n, bytes / 1048576.0);
}

// Loads tile j's chunk table from its cache files (OPEN); 0 = no valid coarse file (an out-of-date one is deleted).
static int LoadTileCache(int j) {
    TileJob* J = &g_jobs[j]; char p[MAX_PATH * 2]; HANDLE h, hf; CacheHead hd; FineHead fh; CacheLeaf* cl = NULL; CacheTex* ct = NULL; DWORD got;
    uint32_t i, l, *slot = NULL, *span = NULL; C3hChunkInfo* inf = NULL; int32_t* map = NULL; uint64_t* foff = NULL; int ok = 0, fineOk = 0;
    if (!g_cacheDir[0]) return 0;
    CachePath(p, sizeof p, j);
    if (!(h = OpenRead(p, 0))) return 0;
    if (!ReadFile(h, &hd, sizeof hd, &got, NULL) || got != sizeof hd || hd.magic != CACHE_MAGIC || hd.version != CACHE_VERSION || hd.lods != LODS
        || hd.splitDepth != SPLIT_DEPTH || hd.cpt != g_cpt || hd.nsrc != (uint32_t)J->nsrc0 || hd.nleaf > 65536 || hd.ntex > 1000000
        || memcmp(hd.srcSize, J->srcSize, sizeof hd.srcSize) || memcmp(hd.srcTime, J->srcTime, sizeof hd.srcTime)) {
        CloseHandle(h); DeleteFileA(p); FinePath(p, sizeof p, j); DeleteFileA(p);
        Log("tile %d %d: cache files out of date, deleted (made again when needed)", J->tx, J->ty); return 0;
    }
    cl = malloc((size_t)hd.nleaf * sizeof *cl + 1); ct = malloc((size_t)hd.ntex * sizeof *ct + 1);
    if (!ReadFile(h, cl, (DWORD)(hd.nleaf * sizeof *cl), &got, NULL) || got != hd.nleaf * sizeof *cl
        || !ReadFile(h, ct, (DWORD)(hd.ntex * sizeof *ct), &got, NULL) || got != hd.ntex * sizeof *ct) goto done;
    map = malloc((size_t)hd.ntex * 4 + 4);
    for (i = 0; i < hd.ntex; i++) {
        int any = 0; ct[i].name[259] = 0; map[i] = -1;
        for (l = 0; l < LODS; l++) if (ct[i].drop[l] != 0xff) { map[i] = TexId(ct[i].name, (int)l, ct[i].drop[l]); any = 1; }
        if (!any) map[i] = TexId(ct[i].name, 0, -1);
    }
    FinePath(p, sizeof p, j);                                     // the fine part, if it is still there and belongs to this coarse part
    if ((hf = OpenRead(p, 0)) != NULL) {
        foff = malloc((size_t)hd.nleaf * LODS * 8 + 8);
        fineOk = ReadFile(hf, &fh, sizeof fh, &got, NULL) && got == sizeof fh && fh.magic == FINE_MAGIC && fh.version == CACHE_VERSION && fh.nleaf == hd.nleaf
              && fh.fineMask == hd.fineMask && !memcmp(fh.srcSize, hd.srcSize, sizeof fh.srcSize) && !memcmp(fh.srcTime, hd.srcTime, sizeof fh.srcTime)
              && ReadFile(hf, foff, (DWORD)(hd.nleaf * LODS * 8), &got, NULL) && got == hd.nleaf * LODS * 8;
        if (!fineOk) { CloseHandle(hf); hf = NULL; DeleteFileA(p); }
    }
    slot = malloc((size_t)hd.nleaf * 4 + 4); span = malloc((size_t)hd.nleaf * 4 + 4); inf = malloc((size_t)hd.nleaf * sizeof *inf + 1);
    for (i = 0; i < hd.nleaf; i++) { inf[i] = cl[i].inf; span[i] = cl[i].span; }
    EnterCriticalSection(&g_tileLock);
    AssignSlots(j, inf, span, hd.nleaf, slot);
    g_tileFineMask[j] = hd.fineMask;
    for (i = 0; i < hd.nleaf; i++) if (slot[i] != NO_SLOT) {
        g_info[slot[i]] = cl[i].inf;
        for (l = 0; l < LODS; l++) g_off[(size_t)slot[i] * LODS + l] = (hd.fineMask >> l & 1) ? (fineOk ? foff[(size_t)i * LODS + l] : 0) : cl[i].off[l];
    }
    g_tileFile[j] = h; g_tileDiskBytes[j] = FileSize(h); g_tileTexMap[j] = map; g_tileNTex[j] = hd.ntex; map = NULL; h = NULL;
    if (fineOk) { g_tileFine[j] = hf; g_tileFineBytes[j] = FileSize(hf); g_fineState[j] = 2; } else g_fineState[j] = hd.fineMask ? 0 : 2;
    g_diskThis += g_tileDiskBytes[j] + g_tileFineBytes[j];
    g_tileSent[j] = 1; g_tileState[j] = 2; g_tilesCached++;
    LeaveCriticalSection(&g_tileLock);
    ok = 1;
done:
    if (h) CloseHandle(h);
    free(cl); free(ct); free(map); free(slot); free(span); free(inf); free(foff);
    return ok;
}

// Writes tile j's freshly cut chunks to its cache files (fineOnly: the coarse file is there, only the fine one is made again), then
// they are served from there; what is in memory becomes a cache entry (worker thread). 0 = not written (disk full: kept in memory).
static int WriteTileCache(int j, const Leaf* lf, const uint32_t* slot, uint32_t n, int fineOnly) {
    TileJob* J = &g_jobs[j]; char p[MAX_PATH * 2], tmp[MAX_PATH * 2]; HANDLE h, hr = NULL, hf = NULL; DWORD w, t0 = GetTickCount(), old = GetTickCount() - 600000;
    uint32_t mask = n ? FineMaskOf(&lf[0].inf) : 0, ntex = 0, i, l, k; int32_t* loc; int32_t* gl = NULL; CacheLeaf* cl = NULL; CacheTex* ct = NULL;
    uint64_t* foff = NULL; uint64_t coarseB = 0, fineB = 0, off, coarseFile = 0, fineFile = 0; int ok = 1; uint8_t* buf = NULL; size_t bufCap = 0;
    if (!g_cacheDir[0]) return 0;
    for (i = 0; i < n; i++) for (l = 0; l < LODS; l++) if (lf[i].cd.blob[l].n) { if ((mask >> l) & 1) fineB += lf[i].cd.blob[l].n; else coarseB += lf[i].cd.blob[l].n; }
    g_writingTile = j;
    if (!DiskRoom(fineB + (fineOnly ? 0 : coarseB) + (64u << 20))) { g_writingTile = -1; return 0; }
    loc = malloc((size_t)g_texCap * 4 + 4); memset(loc, 0xff, (size_t)g_texCap * 4 + 4);
    if (fineOnly) { for (k = 0; k < g_tileNTex[j]; k++) if (g_tileTexMap[j][k] >= 0) loc[g_tileTexMap[j][k]] = (int32_t)k; }
    else {
        for (i = 0; i < n; i++) for (l = 0; l < LODS; l++) if (lf[i].cd.blob[l].n) {
            const C3hChunk* c = (const C3hChunk*)lf[i].cd.blob[l].p; const C3hPart* pt = (const C3hPart*)(c + 1);
            for (k = 0; k < c->n_parts; k++) { int t = pt[k].texture; if (t >= 0 && (uint32_t)t < g_texCap && loc[t] < 0) { loc[t] = (int32_t)ntex; gl = realloc(gl, (ntex + 1) * 4); gl[ntex++] = t; } }
        }
        ct = calloc(ntex + 1, sizeof *ct);
        for (k = 0; k < ntex; k++) { strncpy(ct[k].name, g_tex[gl[k]], 259); memcpy(ct[k].drop, g_texDrop[gl[k]], LODS); }
        // coarse file: chunk table (all LODs' sizes, offsets of the coarse ones), textures, coarse answers
        {   CacheHead hd; cl = calloc(n + 1, sizeof *cl);
            off = sizeof hd + (uint64_t)n * sizeof *cl + (uint64_t)ntex * sizeof *ct;
            for (i = 0; i < n; i++) {
                cl[i].inf = lf[i].inf; cl[i].span = (uint32_t)lf[i].span;
                for (l = 0; l < LODS; l++) { cl[i].inf.bytes[l] = (uint32_t)lf[i].cd.blob[l].n; if (lf[i].cd.blob[l].n && !((mask >> l) & 1)) { cl[i].off[l] = off; off += lf[i].cd.blob[l].n; } }
            }
            memset(&hd, 0, sizeof hd);
            hd.magic = CACHE_MAGIC; hd.version = CACHE_VERSION; hd.nsrc = (uint32_t)J->nsrc0; hd.nleaf = n; hd.ntex = ntex; hd.lods = LODS; hd.splitDepth = SPLIT_DEPTH; hd.cpt = g_cpt; hd.fineMask = mask;
            memcpy(hd.srcSize, J->srcSize, sizeof hd.srcSize); memcpy(hd.srcTime, J->srcTime, sizeof hd.srcTime);
            CachePath(p, sizeof p, j); _snprintf(tmp, sizeof tmp, "%s.tmp", p);
            if (!(h = CreateTmp(tmp))) ok = 0;
            else {
                ok = WriteFile(h, &hd, sizeof hd, &w, NULL) && w == sizeof hd && WriteFile(h, cl, (DWORD)(n * sizeof *cl), &w, NULL) && w == n * sizeof *cl
                  && WriteFile(h, ct, (DWORD)(ntex * sizeof *ct), &w, NULL) && w == ntex * sizeof *ct && WriteBlobs(h, lf, n, ~mask & 0xfu, loc, &buf, &bufCap);
                CloseHandle(h);
                ok = ok && MoveFileExA(tmp, p, MOVEFILE_REPLACE_EXISTING) && (hr = OpenRead(p, 0)) != NULL;
                if (!ok) DeleteFileA(tmp);
            }
            coarseFile = off; }
    }
    if (ok && fineB) {                                            // fine file: offsets of the fine answers, the answers
        FineHead fh; memset(&fh, 0, sizeof fh);
        fh.magic = FINE_MAGIC; fh.version = CACHE_VERSION; fh.nleaf = n; fh.fineMask = mask;
        memcpy(fh.srcSize, J->srcSize, sizeof fh.srcSize); memcpy(fh.srcTime, J->srcTime, sizeof fh.srcTime);
        foff = calloc((size_t)n * LODS + 1, 8); off = sizeof fh + (uint64_t)n * LODS * 8;
        for (i = 0; i < n; i++) for (l = 0; l < LODS; l++) if (((mask >> l) & 1) && lf[i].cd.blob[l].n) { foff[(size_t)i * LODS + l] = off; off += lf[i].cd.blob[l].n; }
        FinePath(p, sizeof p, j); _snprintf(tmp, sizeof tmp, "%s.tmp", p);
        if (!(h = CreateTmp(tmp))) ok = 0;
        else {
            ok = WriteFile(h, &fh, sizeof fh, &w, NULL) && w == sizeof fh && WriteFile(h, foff, (DWORD)((size_t)n * LODS * 8), &w, NULL) && w == (size_t)n * LODS * 8
              && WriteBlobs(h, lf, n, mask, loc, &buf, &bufCap);
            CloseHandle(h);
            ok = ok && MoveFileExA(tmp, p, MOVEFILE_REPLACE_EXISTING) && (hf = OpenRead(p, 0)) != NULL;
            if (!ok) DeleteFileA(tmp);
        }
        fineFile = off;
    }
    free(buf); free(loc); free(ct);
    if (!ok) {
        Log("tile %d %d: writing its cache files failed (%lu): chunks stay in memory", J->tx, J->ty, GetLastError());
        if (hr) { CloseHandle(hr); CachePath(p, sizeof p, j); DeleteFileA(p); }
        free(gl); free(cl); free(foff); g_writingTile = -1; return 0;
    }
    EnterCriticalSection(&g_tileLock);                           // from now on the files have them: what is in memory is a cache (MemTrim)
    for (i = 0; i < n; i++) if (slot[i] != NO_SLOT) for (l = 0; l < LODS; l++) {
        size_t s = (size_t)slot[i] * LODS + l; uint64_t o; Buf* b = &g_chunks[slot[i]].blob[l];
        if ((mask >> l) & 1) o = foff ? foff[(size_t)i * LODS + l] : 0;
        else if (fineOnly) continue;                              // coarse part: unchanged
        else o = cl[i].off[l];
        if (!o) continue;
        if (b->p && !g_off[s]) { g_lazyBytes -= b->n; g_tileBytes[j] -= b->n; g_ramChunks += b->n; g_blobUse[s] = fineOnly ? GetTickCount() : old; }   // whole tile: goes first; fine part again: wanted now
        g_off[s] = o;
    }
    if (!fineOnly) { g_tileFile[j] = hr; g_tileTexMap[j] = gl; g_tileNTex[j] = ntex; gl = NULL; g_tileDiskBytes[j] = coarseFile; g_diskThis += coarseFile; g_tilesCached++; }
    if (hf) { g_tileFine[j] = hf; g_tileFineBytes[j] = fineFile; g_diskThis += fineFile; }
    g_tileFineMask[j] = mask;
    LeaveCriticalSection(&g_tileLock);
    g_writingTile = -1;
    Log("tile %d %d: cache files written (%s%.0f MB coarse, %.0f MB fine, %u textures, %lu ms; cache %.1f GB, others %.1f GB)", J->tx, J->ty, fineOnly ? "fine part again; " : "",
        coarseFile / 1048576.0, fineFile / 1048576.0, fineOnly ? g_tileNTex[j] : ntex, GetTickCount() - t0, g_diskThis / 1073741824.0, g_diskOthers / 1073741824.0);
    free(gl); free(cl); free(foff);
    return 1;
}

// Answers that are only in memory (their cache file could not be written) of tiles nobody used for 20 s go above g_lazyBudget.
static void DropTiles(int keep) {
    DWORD now = GetTickCount(); uint32_t* sl = malloc(((size_t)g_cpt * g_cpt + 65536) * 4);
    EnterCriticalSection(&g_tileLock);
    while (g_lazyBytes > g_lazyBudget) {
        int k, best = -1; DWORD oldest = 0; uint32_t i, n; int l;
        for (k = 0; k < g_njobs; k++) if (g_tileState[k] == 2 && g_fineState[k] != 3 && g_tileBytes[k] && k != keep && now - g_tileUse[k] > 20000 && (best < 0 || now - g_tileUse[k] > oldest)) { best = k; oldest = now - g_tileUse[k]; }
        if (best < 0) break;
        n = TileSlots(best, sl);
        for (i = 0; i < n; i++) for (l = 0; l < LODS; l++) if (!g_off[(size_t)sl[i] * LODS + l]) BlobFree(sl[i], l);
        if (!g_tileFile[best]) g_tileState[best] = 0; else g_fineState[best] = 0;   // cut again when needed
        g_tilesDropped++;
    }
    LeaveCriticalSection(&g_tileLock);
    free(sl);
}

// Cuts tile j (worker thread) and publishes its chunks, then writes its cache files. When its coarse part is cached already (the fine
// part was deleted far away and is wanted again), only the fine answers are kept and the fine file is made again.
static void ReadTile(int j) {
    TileJob* J = &g_jobs[j]; uint32_t i, n, *slot, *span, dropped = 0, mask; int l, recut = g_tileFile[j] != NULL; C3hChunkInfo* inf;
    J->leaf = NULL; J->nleaf = J->cap = J->split = 0; memset(J->tris, 0, sizeof J->tris); memset(J->bytes, 0, sizeof J->bytes); J->nsrc = J->nsrc0;
    ProcessTile(J);
    n = J->nleaf; mask = n ? FineMaskOf(&J->leaf[0].inf) : 0;
    slot = malloc((size_t)n * 4 + 4); span = malloc((size_t)n * 4 + 4); inf = malloc((size_t)n * sizeof *inf + 1);
    for (i = 0; i < n; i++) { inf[i] = J->leaf[i].inf; span[i] = (uint32_t)J->leaf[i].span; }
    EnterCriticalSection(&g_tileLock);
    AssignSlots(j, inf, span, n, slot);
    for (i = 0; i < n; i++) {
        Leaf* L = &J->leaf[i];
        if (slot[i] == NO_SLOT) { for (l = 0; l < LODS; l++) free(L->cd.blob[l].p); memset(&L->cd, 0, sizeof L->cd); dropped++; continue; }
        g_info[slot[i]] = L->inf;
        for (l = 0; l < LODS; l++) {
            Buf* b = &L->cd.blob[l];
            if (recut && !((mask >> l) & 1)) { free(b->p); b->p = NULL; b->n = 0; continue; }   // coarse part: in its file already
            BlobFree(slot[i], l); g_off[(size_t)slot[i] * LODS + l] = 0;
            g_chunks[slot[i]].blob[l] = *b; g_lazyBytes += b->n; g_tileBytes[j] += b->n;
        }
    }
    g_tileFineMask[j] = mask; g_tilesRead++;
    MemoryBarrier(); g_fineState[j] = 2; g_tileState[j] = 2;
    LeaveCriticalSection(&g_tileLock);
    if (dropped) Log("tile %d %d: %u pieces dropped (no free slots)", J->tx, J->ty, dropped);
    if (n) WriteTileCache(j, J->leaf, slot, n, recut);
    free(J->leaf); J->leaf = NULL; J->nleaf = J->cap = 0;
    free(slot); free(span); free(inf);
    DropTiles(j);
}

// Gives memory back when the machine needs it (available memory below g_ramReserve) or above g_ramCap: chunk answers that are
// also in a cache file, least recently used first (not the ones used in the last 2 s), then texture files.
typedef struct { DWORD use; uint32_t key; } UseKey;
static DWORD g_cmpNow;
static int CmpUse(const void* a, const void* b) { DWORD x = g_cmpNow - ((const UseKey*)a)->use, y = g_cmpNow - ((const UseKey*)b)->use; return x > y ? -1 : x < y; }
// extra: memory about to be needed besides the cache (cutting a tile needs ~3x its source files for a while): made free beforehand
static void MemTrimFor(uint64_t extra) {
    int64_t need = (int64_t)extra - MemHeadroom(); uint32_t i, l, n = 0, k; UseKey* cand; DWORD now = GetTickCount(); unsigned freed = 0; uint64_t before = g_ramChunks + g_texCacheBytes;
    if (need <= 0 || !g_lazy) return;
    g_cmpNow = now;
    need += 128ll << 20;                                          // a little more, so it does not run again at once
    EnterCriticalSection(&g_tileLock);
    cand = malloc(((size_t)g_nextExtra * LODS + 1) * sizeof *cand);
    for (i = 0; i < g_nextExtra; i++) for (l = 0; l < LODS; l++) {
        size_t s = (size_t)i * LODS + l;
        if (g_chunks[i].blob[l].p && g_off[s] && now - g_blobUse[s] > 2000) { cand[n].use = g_blobUse[s]; cand[n].key = (uint32_t)s; n++; }
    }
    qsort(cand, n, sizeof *cand, CmpUse);
    {   int64_t share = (int64_t)((double)need * (double)g_ramChunks / (double)(g_ramChunks + g_texCacheBytes + 1));   // each kind gives
        for (k = 0; k < n && share > 0; k++) {                                                                          // back by its size
            Buf* b = &g_chunks[cand[k].key / LODS].blob[cand[k].key % LODS];
            need -= (int64_t)b->n; share -= (int64_t)b->n; g_ramChunks -= b->n; free(b->p); b->p = NULL; b->n = 0; g_ramEvicted++; freed++;
        } }
    LeaveCriticalSection(&g_tileLock);
    free(cand);
    if (need > 0) {
        EnterCriticalSection(&g_texFileLock);
        TexEvict(-1, g_texCacheBytes > (uint64_t)need ? g_texCacheBytes - (uint64_t)need : 0);
        LeaveCriticalSection(&g_texFileLock);
    }
    Log("memory: gave back %.0f MB (%u chunk answers, the rest texture files) for the game and Windows%s; now holding %.0f MB",
        (double)(before - g_ramChunks - g_texCacheBytes) / 1048576.0, freed, extra ? " (before cutting a tile)" : "", (double)(g_ramChunks + g_texCacheBytes) / 1048576.0);
}
static void MemTrim(void) { MemTrimFor(0); }

// While flying: the fine cache file of every tile more than g_fineKm from the camera is deleted, both files beyond g_keepKm (worker,
// every 5 s). Both radii stay at least 5 km beyond what the mod may want (view range + look-ahead), so nothing in view is deleted.
static void CacheSweep(void) {
    static DWORD last; int j; double fineR, keepR;
    if (!g_camKnown || !g_lazy || GetTickCount() - last < 5000) return;
    last = GetTickCount();
    fineR = g_fineKm * 1000.0; if (fineR < g_needR + 5000.0) fineR = g_needR + 5000.0;
    keepR = g_keepKm * 1000.0; if (keepR < fineR) keepR = fineR;
    for (j = 0; j < g_njobs && g_lazy; j++) {
        double d;
        if (g_tileState[j] != 2 || g_fineState[j] == 3 || (!g_tileFile[j] && !g_tileFine[j])) continue;
        d = TileDist(j);
        if (d > keepR && g_tileFile[j]) DeleteTileCache(j, 1, d);
        else if (d > fineR && g_tileFine[j]) DeleteTileCache(j, 0, d);
    }
}

// Ahead of need (worker): chunk c's answer at LOD l from tile j's cache file into memory, with its textures.
static void AheadChunk(int j, uint32_t c, int l) {
    uint64_t off; uint32_t n, k; uint8_t* p; DWORD got = 0; OVERLAPPED o; HANDLE h; HANDLE* bg; C3hChunk* ch; C3hPart* pt; int fine = IsFine(j, l);
    EnterCriticalSection(&g_tileLock);
    off = g_off[(size_t)c * LODS + l]; n = g_info[c].bytes[l];
    if (g_chunks[c].blob[l].p || !off || !n || !(fine ? g_tileFine[j] : g_tileFile[j])) { LeaveCriticalSection(&g_tileLock); return; }
    LeaveCriticalSection(&g_tileLock);
    if (!MemRoom(n)) return;
    bg = fine ? &g_tileFineBg[j] : &g_tileFileBg[j];
    if (!(h = *bg)) {
        char path[MAX_PATH * 2];
        if (fine) FinePath(path, sizeof path, j); else CachePath(path, sizeof path, j);
        if (!(h = OpenRead(path, 1))) return;
        *bg = h;
    }
    if (!(p = malloc(n))) return;
    memset(&o, 0, sizeof o); o.Offset = (DWORD)off; o.OffsetHigh = (DWORD)(off >> 32);
    if (!ReadFile(h, p, n, &got, &o) || got != n) { free(p); return; }
    ch = (C3hChunk*)p; pt = (C3hPart*)(ch + 1);
    for (k = 0; k < ch->n_parts; k++) if (pt[k].texture >= 0) pt[k].texture = (uint32_t)pt[k].texture < g_tileNTex[j] ? g_tileTexMap[j][pt[k].texture] : -1;
    EnterCriticalSection(&g_tileLock);
    if (!g_chunks[c].blob[l].p && g_off[(size_t)c * LODS + l]) { g_chunks[c].blob[l].p = p; g_chunks[c].blob[l].n = n; g_ramChunks += n; g_blobUse[(size_t)c * LODS + l] = GetTickCount(); g_aheadLoaded++; p = NULL; }
    LeaveCriticalSection(&g_tileLock);
    if (p) { free(p); return; }
    {   int ids[256]; uint32_t ni = 0;                            // its textures (ids copied under the lock, files read outside)
        EnterCriticalSection(&g_tileLock);
        if (g_chunks[c].blob[l].p) {
            const C3hChunk* c2 = (const C3hChunk*)g_chunks[c].blob[l].p; const C3hPart* q = (const C3hPart*)(c2 + 1);
            for (k = 0; k < c2->n_parts && ni < 256; k++) if (q[k].texture >= 0) ids[ni++] = q[k].texture;
        }
        LeaveCriticalSection(&g_tileLock);
        for (k = 0; k < ni; k++) if (MemRoom(4u << 20)) TexEnsure(ids[k], 1, NULL);
    }
}
// a tile is wanted for cutting (not cut yet, or its fine part is wanted again), asked for within the last 10 s
static int FineWanted(int k, DWORD now) { return g_tileState[k] == 2 && g_fineState[k] == 0 && g_fineWant[k] && now - g_fineWant[k] < 10000; }
static int AnyTileWanted(void) { int k; DWORD now = GetTickCount(); for (k = 0; k < g_njobs; k++) if (g_tileState[k] == 1 || FineWanted(k, now)) return 1; return 0; }
// Works through the mod's list of chunks it will probably want soon (nearest first): tiles not cut yet (or without their fine part when
// a fine LOD is on the list) are queued for cutting, behind the ones the mod waits for; chunks of cut tiles are loaded into memory.
// Returns when the list is done or replaced, or a tile is wanted.
static void AheadWork(void) {
    LONG gen = g_prefGen; uint32_t k;
    for (k = 0; g_lazy; k++) {
        C3hPrefetchItem it; uint32_t j; LONG st; DWORD now = GetTickCount(); int cut = 0;
        EnterCriticalSection(&g_prefLock);
        if (gen != g_prefGen || k >= g_npref) { LeaveCriticalSection(&g_prefLock); return; }
        it = g_pref[k];
        LeaveCriticalSection(&g_prefLock);
        if (AnyTileWanted()) return;
        CacheSweep();                                             // (every 5 s at most)
        if (it.chunk >= g_cap || it.lod < 0 || it.lod >= LODS || (j = g_slotTile[it.chunk]) == NO_SLOT) continue;
        EnterCriticalSection(&g_tileLock);
        st = g_tileState[j];
        if (st == 0 || st == 1) {                                 // not cut yet: wanted, a bit behind the tiles the mod waits for
            float d = it.dist + 2000.0f;
            if (st == 0 || now - g_tileReq[j] > 1000 || d < g_tileDist[j]) g_tileDist[j] = d;
            g_tileState[j] = 1; g_tileReq[j] = now; cut = 1;
        } else if (st == 2 && IsFine((int)j, it.lod) && g_fineState[j] == 0 && g_info[it.chunk].bytes[it.lod]) {   // fine part let go: again
            float d = it.dist + 2000.0f;
            if (now - g_fineWant[j] > 1000 || d < g_fineDist[j]) g_fineDist[j] = d;
            g_fineWant[j] = now; cut = 1;
        }
        LeaveCriticalSection(&g_tileLock);
        if (cut) return;
        if (st == 2) AheadChunk((int)j, it.chunk, it.lod);
    }
}

// Background worker: gives memory back when needed, deletes cache files far from the camera, cuts the wanted tiles (nearest to the
// camera first; tiles nobody asked for in 10 s are forgotten), then loads what the mod will probably want soon.
static DWORD WINAPI LazyWorker(LPVOID unused) {
    (void)unused;
    for (;;) {
        WaitForSingleObject(g_workEv, 250);
        MemTrim();
        CacheSweep();
        for (;;) {
            int j = -1, k, fine = 0; float bd = 1e30f; DWORD now = GetTickCount();
            EnterCriticalSection(&g_tileLock);
            for (k = 0; k < g_njobs && g_lazy; k++) {
                if (g_tileState[k] == 1) {
                    if (now - g_tileReq[k] > 10000) { g_tileState[k] = 0; continue; }
                    if (g_tileDist[k] < bd) { bd = g_tileDist[k]; j = k; fine = 0; }
                } else if (FineWanted(k, now) && g_fineDist[k] < bd) { bd = g_fineDist[k]; j = k; fine = 1; }
            }
            if (j >= 0) { if (fine) g_fineState[j] = 3; else g_tileState[j] = 3; g_busyTile = j; }
            LeaveCriticalSection(&g_tileLock);
            if (j < 0) break;
            Log("tile %d %d: %s (wanted at %.0f m)", g_jobs[j].tx, g_jobs[j].ty, fine ? "cutting its fine part again" : "reading", bd);
            {   uint64_t src = 0; int s; for (s = 0; s < g_jobs[j].nsrc0; s++) src += g_jobs[j].srcSize[s];
                MemTrimFor(src * 3); }                            // room for cutting it, from our own cache (not from the game)
            ReadTile(j);
            g_busyTile = -1;
            MemTrim();
            CacheSweep();                                         // (also between tiles: after a jump there may be many to cut)
        }
        g_aheadBusy = 1;
        if (g_lazy) AheadWork();
        g_aheadBusy = 0;
    }
    return 0;
}

// Some native autogen textures are PNG files named .dds (the game's loader takes both). They become an uncompressed 32-bit DDS
// (B8G8R8A8, full mip chain, box filtered) once, in place of the file's bytes.
static int PngToDds(Buf* f) {
    int w, h, comp, mips = 1, m; uint8_t* rgba = stbi_load_from_memory(f->p, (int)f->n, &w, &h, &comp, 4); size_t total = 0, off = 128; uint8_t* d; uint32_t v;
    if (!rgba) return 0;
    while ((w >> (mips - 1)) > 1 || (h >> (mips - 1)) > 1) mips++;
    for (m = 0; m < mips; m++) { int mw = w >> m, mh = h >> m; if (!mw) mw = 1; if (!mh) mh = 1; total += (size_t)mw * mh * 4; }
    d = calloc(128 + total, 1);
    if (!d) { stbi_image_free(rgba); return 0; }
    memcpy(d, "DDS ", 4);
    v = 124; memcpy(d + 4, &v, 4); v = 0x2100F; memcpy(d + 8, &v, 4); memcpy(d + 12, &h, 4); memcpy(d + 16, &w, 4);
    v = (uint32_t)w * 4; memcpy(d + 20, &v, 4); memcpy(d + 28, &mips, 4);
    v = 32; memcpy(d + 76, &v, 4); v = 0x41; memcpy(d + 80, &v, 4); v = 32; memcpy(d + 88, &v, 4);
    v = 0x00ff0000; memcpy(d + 92, &v, 4); v = 0x0000ff00; memcpy(d + 96, &v, 4); v = 0x000000ff; memcpy(d + 100, &v, 4); v = 0xff000000; memcpy(d + 104, &v, 4);
    v = 0x401008; memcpy(d + 108, &v, 4);
    {   size_t i, n = (size_t)w * h; uint8_t* o = d + off;                // level 0: RGBA -> BGRA
        for (i = 0; i < n; i++) { o[i * 4] = rgba[i * 4 + 2]; o[i * 4 + 1] = rgba[i * 4 + 1]; o[i * 4 + 2] = rgba[i * 4]; o[i * 4 + 3] = rgba[i * 4 + 3]; } }
    for (m = 1; m < mips; m++) {                                          // each level: 2x2 box filter of the previous one
        int pw = w >> (m - 1), ph = h >> (m - 1), mw = w >> m, mh = h >> m, x, y, c; const uint8_t* src; uint8_t* dst;
        if (!pw) pw = 1; if (!ph) ph = 1; if (!mw) mw = 1; if (!mh) mh = 1;
        src = d + off; off += (size_t)pw * ph * 4; dst = d + off;
        for (y = 0; y < mh; y++) for (x = 0; x < mw; x++) for (c = 0; c < 4; c++) {
            int x0 = x * 2 < pw ? x * 2 : pw - 1, x1 = x * 2 + 1 < pw ? x * 2 + 1 : pw - 1, y0 = y * 2 < ph ? y * 2 : ph - 1, y1 = y * 2 + 1 < ph ? y * 2 + 1 : ph - 1;
            dst[((size_t)y * mw + x) * 4 + c] = (uint8_t)((src[((size_t)y0 * pw + x0) * 4 + c] + src[((size_t)y0 * pw + x1) * 4 + c] + src[((size_t)y1 * pw + x0) * 4 + c] + src[((size_t)y1 * pw + x1) * 4 + c] + 2) / 4);
        }
    }
    stbi_image_free(rgba);
    free(f->p); f->p = d; f->n = 128 + total;
    return 1;
}

// ---- mip levels for textures that have none ---------------------------------------------------------------------
// About half of the native autogen textures (Slovenia3: 81 of 146 DDS files) are a single level. The game's loader builds the
// mip chain when it loads them; without it distant buildings shimmer and look pixelated. So, once per texture: level 0 decoded,
// 2x2 box filter per level (colour weighted by alpha, so cut-out edges do not turn black), each level encoded again in the
// file's format (simple range fit; BC1 keeps 1-bit alpha). Level 0 stays byte for byte. BC textures get their size rounded up
// to a multiple of 4 (the blocks already cover it; native D3D11 needs it), so every level's block layout is consistent.
typedef struct { uint8_t r, g, b, a; } Px;
static void Rgb565(uint16_t c, Px* p) { p->r = (uint8_t)(((c >> 11) & 31) * 255 / 31); p->g = (uint8_t)(((c >> 5) & 63) * 255 / 63); p->b = (uint8_t)((c & 31) * 255 / 31); p->a = 255; }
static uint16_t To565(float r, float g, float b) {
    int R = (int)(r * 31 / 255 + 0.5f), G = (int)(g * 63 / 255 + 0.5f), B = (int)(b * 31 / 255 + 0.5f);
    R = R < 0 ? 0 : R > 31 ? 31 : R; G = G < 0 ? 0 : G > 63 ? 63 : G; B = B < 0 ? 0 : B > 31 ? 31 : B;
    return (uint16_t)(R << 11 | G << 5 | B);
}
static void ColorPalette(uint16_t c0, uint16_t c1, int four, Px pal[4]) {
    int k; Rgb565(c0, &pal[0]); Rgb565(c1, &pal[1]);
    if (four) for (k = 0; k < 3; k++) { (&pal[2].r)[k] = (uint8_t)((2 * (&pal[0].r)[k] + (&pal[1].r)[k] + 1) / 3); (&pal[3].r)[k] = (uint8_t)(((&pal[0].r)[k] + 2 * (&pal[1].r)[k] + 1) / 3); }
    else { for (k = 0; k < 3; k++) (&pal[2].r)[k] = (uint8_t)(((&pal[0].r)[k] + (&pal[1].r)[k]) / 2); pal[3].r = pal[3].g = pal[3].b = 0; }
    pal[2].a = 255; pal[3].a = four ? 255 : 0;
}
static void DecodeBlock(const uint8_t* b, int bs, int kind, Px out[16]) {          // kind 1 = BC1 (8 bytes), 2 = BC2, 3 = BC3 (16 bytes)
    const uint8_t* c = b + (bs == 16 ? 8 : 0); uint16_t c0 = (uint16_t)(c[0] | c[1] << 8), c1 = (uint16_t)(c[2] | c[3] << 8); Px pal[4]; int i;
    uint32_t idx = (uint32_t)c[4] | (uint32_t)c[5] << 8 | (uint32_t)c[6] << 16 | (uint32_t)c[7] << 24;
    ColorPalette(c0, c1, bs == 16 || c0 > c1, pal);
    for (i = 0; i < 16; i++) out[i] = pal[(idx >> (2 * i)) & 3];
    if (kind == 2) for (i = 0; i < 16; i++) out[i].a = (uint8_t)(((b[i / 2] >> (4 * (i & 1))) & 15) * 17);   // BC2
    else if (kind == 3) {                                                                                              // BC3
        uint8_t a[8]; uint64_t ai = 0; int k;
        a[0] = b[0]; a[1] = b[1];
        if (a[0] > a[1]) for (k = 1; k < 7; k++) a[k + 1] = (uint8_t)(((7 - k) * a[0] + k * a[1] + 3) / 7);
        else { for (k = 1; k < 5; k++) a[k + 1] = (uint8_t)(((5 - k) * a[0] + k * a[1] + 2) / 5); a[6] = 0; a[7] = 255; }
        for (k = 0; k < 6; k++) ai |= (uint64_t)b[2 + k] << (8 * k);
        for (i = 0; i < 16; i++) out[i].a = a[(ai >> (3 * i)) & 7];
    }
}
static void EncodeColor(const Px p[16], uint8_t* o, int allowTransparent) {       // BC1 colour block (BC2/BC3: allowTransparent 0)
    float mean[3] = {0}, ax[3] = {1, 1, 1}, lo = 1e30f, hi = -1e30f; int i, k, n = 0, transp = 0, it; uint16_t c0, c1; Px pal[4]; uint32_t idx = 0;
    for (i = 0; i < 16; i++) { if (allowTransparent && p[i].a < 128) { transp = 1; continue; } for (k = 0; k < 3; k++) mean[k] += (&p[i].r)[k]; n++; }
    if (!n) { o[0] = o[1] = o[2] = o[3] = 0; o[4] = o[5] = o[6] = o[7] = 0xff; return; }   // all transparent
    for (k = 0; k < 3; k++) mean[k] /= n;
    for (it = 0; it < 4; it++) {                                                  // principal axis (power iteration on the covariance)
        float nx[3] = {0}, l;
        for (i = 0; i < 16; i++) { float d[3], dot; if (allowTransparent && p[i].a < 128) continue;
            for (k = 0; k < 3; k++) d[k] = (&p[i].r)[k] - mean[k];
            dot = d[0] * ax[0] + d[1] * ax[1] + d[2] * ax[2]; for (k = 0; k < 3; k++) nx[k] += dot * d[k]; }
        l = sqrtf(nx[0] * nx[0] + nx[1] * nx[1] + nx[2] * nx[2]); if (l < 1e-6f) break;
        for (k = 0; k < 3; k++) ax[k] = nx[k] / l;
    }
    for (i = 0; i < 16; i++) { float t; if (allowTransparent && p[i].a < 128) continue;
        t = ((&p[i].r)[0] - mean[0]) * ax[0] + ((&p[i].r)[1] - mean[1]) * ax[1] + ((&p[i].r)[2] - mean[2]) * ax[2];
        if (t < lo) lo = t; if (t > hi) hi = t; }
    c0 = To565(mean[0] + ax[0] * hi, mean[1] + ax[1] * hi, mean[2] + ax[2] * hi); c1 = To565(mean[0] + ax[0] * lo, mean[1] + ax[1] * lo, mean[2] + ax[2] * lo);
    if (transp) { if (c0 > c1) { uint16_t t = c0; c0 = c1; c1 = t; } }          // 3 colours + transparent: c0 <= c1
    else if (c0 < c1) { uint16_t t = c0; c0 = c1; c1 = t; }                       // 4 colours: c0 > c1 (equal: index 0 everywhere)
    ColorPalette(c0, c1, !transp && c0 > c1, pal);
    for (i = 0; i < 16; i++) {
        int best = 0, bd = 1 << 30, nk = transp ? 3 : 4;
        if (transp && p[i].a < 128) best = 3;
        else for (k = 0; k < nk; k++) { int dr = p[i].r - pal[k].r, dg = p[i].g - pal[k].g, db = p[i].b - pal[k].b, d = dr * dr + dg * dg + db * db; if (d < bd) { bd = d; best = k; } }
        if (!transp && c0 == c1) best = 0;
        idx |= (uint32_t)best << (2 * i);
    }
    o[0] = (uint8_t)c0; o[1] = (uint8_t)(c0 >> 8); o[2] = (uint8_t)c1; o[3] = (uint8_t)(c1 >> 8);
    o[4] = (uint8_t)idx; o[5] = (uint8_t)(idx >> 8); o[6] = (uint8_t)(idx >> 16); o[7] = (uint8_t)(idx >> 24);
}
static void EncodeAlphaBC3(const Px p[16], uint8_t* o) {
    uint8_t lo = 255, hi = 0, a[8]; uint64_t ai = 0; int i, k;
    for (i = 0; i < 16; i++) { if (p[i].a < lo) lo = p[i].a; if (p[i].a > hi) hi = p[i].a; }
    o[0] = hi; o[1] = lo;
    if (hi == lo) { memset(o + 2, 0, 6); return; }
    a[0] = hi; a[1] = lo; for (k = 1; k < 7; k++) a[k + 1] = (uint8_t)(((7 - k) * hi + k * lo + 3) / 7);
    for (i = 0; i < 16; i++) { int best = 0, bd = 1 << 30; for (k = 0; k < 8; k++) { int d = abs(p[i].a - a[k]); if (d < bd) { bd = d; best = k; } } ai |= (uint64_t)best << (3 * i); }
    for (k = 0; k < 6; k++) o[2 + k] = (uint8_t)(ai >> (8 * k));
}
static int GenMips(Buf* f, int* outMips) {
    uint32_t hgt, wid, mips, pf, fourcc, bits, W, H, full = 1, m, v; int bs = 0, kind = 0; size_t total = 0, off = 128, l0; uint8_t* d; Px* img; Px* nxt;
    memcpy(&hgt, f->p + 12, 4); memcpy(&wid, f->p + 16, 4); memcpy(&mips, f->p + 28, 4); memcpy(&pf, f->p + 80, 4); memcpy(&fourcc, f->p + 84, 4); memcpy(&bits, f->p + 88, 4);
    if (mips > 1 || !wid || !hgt) return 0;
    if (pf & 4) { if (fourcc == 0x31545844) { bs = 8; kind = 1; } else if (fourcc == 0x33545844) { bs = 16; kind = 2; } else if (fourcc == 0x35545844) { bs = 16; kind = 3; } else return 0; }
    else if (bits != 32) return 0;
    W = bs ? (wid + 3) & ~3u : wid; H = bs ? (hgt + 3) & ~3u : hgt;
    while ((W >> (full - 1)) > 1 || (H >> (full - 1)) > 1) full++;
    if (full < 2) return 0;
    l0 = bs ? (size_t)(W / 4) * (H / 4) * bs : (size_t)W * H * 4;
    if (128 + l0 > f->n) return 0;
    for (m = 0; m < full; m++) { uint32_t mw = W >> m, mh = H >> m; if (!mw) mw = 1; if (!mh) mh = 1; total += bs ? (size_t)((mw + 3) / 4) * ((mh + 3) / 4) * bs : (size_t)mw * mh * 4; }
    d = malloc(128 + total); img = malloc((size_t)W * H * sizeof(Px)); nxt = malloc((size_t)((W + 1) / 2) * ((H + 1) / 2) * sizeof(Px) + sizeof(Px));
    if (!d || !img || !nxt) { free(d); free(img); free(nxt); return 0; }
    memcpy(d, f->p, 128); memcpy(d + 128, f->p + 128, l0);                  // header, level 0 as it is
    memcpy(d + 12, &H, 4); memcpy(d + 16, &W, 4); memcpy(d + 28, &full, 4);
    v = bs ? (uint32_t)l0 : W * 4; memcpy(d + 20, &v, 4);
    memcpy(&v, d + 8, 4); v |= 0x20000; memcpy(d + 8, &v, 4);                // DDSD_MIPMAPCOUNT
    memcpy(&v, d + 108, 4); v |= 0x401008; memcpy(d + 108, &v, 4);           // complex, texture, mipmap
    if (bs) {                                                                 // decode level 0
        uint32_t bx, by, i;
        for (by = 0; by < H / 4; by++) for (bx = 0; bx < W / 4; bx++) {
            Px blk[16]; DecodeBlock(f->p + 128 + ((size_t)by * (W / 4) + bx) * bs, bs, kind, blk);
            if (kind == 1) for (i = 0; i < 16; i++) if (blk[i].a == 0) blk[i].r = blk[i].g = blk[i].b = 0;
            for (i = 0; i < 16; i++) img[((size_t)by * 4 + i / 4) * W + bx * 4 + i % 4] = blk[i];
        }
    } else { size_t i; const uint8_t* s = f->p + 128; for (i = 0; i < (size_t)W * H; i++) { img[i].b = s[i * 4]; img[i].g = s[i * 4 + 1]; img[i].r = s[i * 4 + 2]; img[i].a = s[i * 4 + 3]; } }
    off = 128 + l0;
    for (m = 1; m < full; m++) {
        uint32_t pw = W >> (m - 1), ph = H >> (m - 1), mw = W >> m, mh = H >> m, x, y; Px* t;
        if (!pw) pw = 1; if (!ph) ph = 1; if (!mw) mw = 1; if (!mh) mh = 1;
        for (y = 0; y < mh; y++) for (x = 0; x < mw; x++) {                   // 2x2 box, colour weighted by alpha
            uint32_t xs[2] = { x * 2 < pw ? x * 2 : pw - 1, x * 2 + 1 < pw ? x * 2 + 1 : pw - 1 }, ys[2] = { y * 2 < ph ? y * 2 : ph - 1, y * 2 + 1 < ph ? y * 2 + 1 : ph - 1 };
            uint32_t sa = 0, sr = 0, sg = 0, sb = 0, ur = 0, ug = 0, ub = 0; int q; Px o;
            for (q = 0; q < 4; q++) { const Px* s = &img[(size_t)ys[q / 2] * pw + xs[q % 2]]; sa += s->a; sr += s->r * s->a; sg += s->g * s->a; sb += s->b * s->a; ur += s->r; ug += s->g; ub += s->b; }
            if (sa) { o.r = (uint8_t)((sr + sa / 2) / sa); o.g = (uint8_t)((sg + sa / 2) / sa); o.b = (uint8_t)((sb + sa / 2) / sa); }
            else { o.r = (uint8_t)((ur + 2) / 4); o.g = (uint8_t)((ug + 2) / 4); o.b = (uint8_t)((ub + 2) / 4); }
            o.a = (uint8_t)((sa + 2) / 4);
            nxt[(size_t)y * mw + x] = o;
        }
        t = img; img = nxt; nxt = t;                                          // (nxt is big enough for every following level)
        if (bs) {
            uint32_t bx, by, nbx = (mw + 3) / 4, nby = (mh + 3) / 4; int i;
            for (by = 0; by < nby; by++) for (bx = 0; bx < nbx; bx++) {
                Px blk[16]; uint8_t* o = d + off + ((size_t)by * nbx + bx) * bs;
                for (i = 0; i < 16; i++) { uint32_t px = bx * 4 + i % 4, py = by * 4 + i / 4; if (px >= mw) px = mw - 1; if (py >= mh) py = mh - 1; blk[i] = img[(size_t)py * mw + px]; }
                if (kind == 1) EncodeColor(blk, o, 1);
                else if (kind == 2) { int k; for (k = 0; k < 8; k++) o[k] = (uint8_t)(((blk[2 * k].a * 15 + 127) / 255) | ((blk[2 * k + 1].a * 15 + 127) / 255) << 4); EncodeColor(blk, o + 8, 0); }
                else { EncodeAlphaBC3(blk, o); EncodeColor(blk, o + 8, 0); }
            }
            off += (size_t)nbx * nby * bs;
        } else { size_t i; uint8_t* o = d + off; for (i = 0; i < (size_t)mw * mh; i++) { o[i * 4] = img[i].b; o[i * 4 + 1] = img[i].g; o[i * 4 + 2] = img[i].r; o[i * 4 + 3] = img[i].a; } off += (size_t)mw * mh * 4; }
    }
    free(img); free(nxt);
    free(f->p); f->p = d; f->n = 128 + total; *outMips = (int)full;
    return 1;
}

// Texture files stay in memory up to g_texBudget (a photo-scenery landscape has GBs of them) and while the machine has memory to
// spare (MemTrim); the least recently used go first. Under g_texFileLock.
static void TexEvict(int keep, uint64_t limit) {
    while (g_texCacheBytes > limit) {
        uint32_t i, n = g_ntex; int best = -1; DWORD oldest = 0, now = GetTickCount();
        for (i = 0; i < n; i++) if ((int)i != keep && g_texfile[i].p && (best < 0 || now - g_texLast[i] > oldest)) { best = (int)i; oldest = now - g_texLast[i]; }
        if (best < 0) break;
        g_texCacheBytes -= g_texfile[best].n; free(g_texfile[best].p); g_texfile[best].p = NULL; g_texfile[best].n = 0; g_texEvicted++;
    }
}
// Where a texture string of a tile file lives. The autogen textures are relative to Autogen\ ("Textures\Office7.dds"), but the tile's own
// ground texture is stored relative to the game folder ("Landscapes\<landscape>\Textures\tXXXYYY.dds"), as Condor itself reads it.
static void TexPath(char* p, size_t cap, const char* tex) {
    if (!_strnicmp(tex, "Landscapes\\", 11) && g_gameDir[0]) _snprintf(p, cap, "%s\\%s", g_gameDir, tex);
    else _snprintf(p, cap, "%s\\Autogen\\%s", g_dir, tex);
}
// Makes sure texture id's file is in memory (read, PNG -> DDS, mip levels made); the reading happens outside the lock.
// low = read with a low I/O priority (the worker, ahead of need). 0 = cannot be read.
static int TexEnsure(int id, int low, char* msg) {
    char p[MAX_PATH * 2]; Buf f;
    EnterCriticalSection(&g_texFileLock);
    if (g_texfile[id].p) { g_texLast[id] = GetTickCount(); LeaveCriticalSection(&g_texFileLock); return 1; }
    LeaveCriticalSection(&g_texFileLock);
    TexPath(p, sizeof p, g_tex[id]);
    f = low ? ReadFileLow(p) : ReadFileAll(p);
    if (!f.p) { if (msg) sprintf(msg, "cannot read %s", p); return 0; }
    if (f.n >= 8 && !memcmp(f.p, "\x89PNG", 4)) { if (PngToDds(&f)) Log("TEXTURE %d: %s is a PNG, converted to a 32-bit DDS", id, g_tex[id]); }
    else if (f.n >= 128 && !memcmp(f.p, "DDS ", 4)) {
        int nm = 0; DWORD t0 = GetTickCount();
        if (GenMips(&f, &nm)) Log("TEXTURE %d: %s had no mip levels: %d generated (%lu ms)", id, g_tex[id], nm, GetTickCount() - t0);
    }
    EnterCriticalSection(&g_texFileLock);
    if (!g_texfile[id].p) { g_texfile[id] = f; g_texCacheBytes += f.n; if (low) g_texAhead++; } else free(f.p);
    g_texLast[id] = GetTickCount();
    TexEvict(id, g_texBudget);
    LeaveCriticalSection(&g_texFileLock);
    return 1;
}

static size_t MakeTextureLocked(uint8_t* dst, size_t cap, int id, int drop, char* msg);
static size_t MakeTexture(uint8_t* dst, size_t cap, int id, int drop, char* msg) {
    size_t r;
    if (id < 0 || (uint32_t)id >= g_ntex) { sprintf(msg, "bad texture id %d", id); return 0; }
    if (!TexEnsure(id, 0, msg)) return 0;
    EnterCriticalSection(&g_texFileLock); r = MakeTextureLocked(dst, cap, id, drop, msg); LeaveCriticalSection(&g_texFileLock);
    return r;
}
// DDS with the first <drop> mip levels removed (DXT1/3/5 or 32-bit uncompressed, no DX10 header).
static size_t MakeTextureLocked(uint8_t* dst, size_t cap, int id, int drop, char* msg) {
    Buf* f; uint32_t hgt, wid, mips, pfFlags, fourcc, bits; size_t off = 128, sz; int bs = 0, i;
    f = &g_texfile[id];
    if (!f->p) { sprintf(msg, "texture %d was let go meanwhile", id); return 0; }
    g_texLast[id] = GetTickCount();
    if (f->n < 128 || memcmp(f->p, "DDS ", 4)) { sprintf(msg, "not a DDS: %s", g_tex[id]); return 0; }
    memcpy(&hgt, f->p + 12, 4); memcpy(&wid, f->p + 16, 4); memcpy(&mips, f->p + 28, 4);
    memcpy(&pfFlags, f->p + 80, 4); memcpy(&fourcc, f->p + 84, 4); memcpy(&bits, f->p + 88, 4);
    if (mips < 1) mips = 1;
    if (pfFlags & 4) { if (fourcc == 0x31545844) bs = 8; else if (fourcc == 0x33545844 || fourcc == 0x35545844) bs = 16; }
    else if (bits != 32) { sprintf(msg, "unsupported DDS format in %s", g_tex[id]); return 0; }
    if (drop >= (int)mips) drop = (int)mips - 1;
    for (i = 0; i < drop; i++) {
        uint32_t w = wid >> i, h = hgt >> i; if (!w) w = 1; if (!h) h = 1;
        off += bs ? (size_t)((w + 3) / 4) * ((h + 3) / 4) * bs : (size_t)w * h * 4;
    }
    if (off > f->n) { sprintf(msg, "truncated DDS %s", g_tex[id]); return 0; }
    sz = 128 + (f->n - off);
    if (sz > cap) { sprintf(msg, "texture too large"); return 0; }
    memcpy(dst, f->p, 128); memcpy(dst + 128, f->p + off, f->n - off);
    {   uint32_t w = wid >> drop, h = hgt >> drop, m = mips - drop, lin; if (!w) w = 1; if (!h) h = 1;
        lin = bs ? ((w + 3) / 4) * ((h + 3) / 4) * bs : w * 4;
        memcpy(dst + 12, &h, 4); memcpy(dst + 16, &w, 4); memcpy(dst + 28, &m, 4); memcpy(dst + 20, &lin, 4); }
    return sz;
}

// CHUNK request on a big landscape: never waits for a tile to be cut (that is the worker's job, nearest wanted tile first).
static void ServeLazy(C3hHeader* hd, uint8_t* arena, uint32_t c, int l) {
    uint32_t j; DWORD now = GetTickCount(); float d = hd->req_arg[2] > 0 ? (float)hd->req_arg[2] : 0.0f; LONG st; size_t s = (size_t)c * LODS + l;
    if (c >= g_cap || (j = g_slotTile[c]) == NO_SLOT) { hd->status = -1; sprintf(hd->resp_msg, "chunk %u: no such slot", c); return; }
    EnterCriticalSection(&g_tileLock);
    g_tileUse[j] = now;
    if (now - g_tileReq[j] > 1000 || d < g_tileDist[j]) g_tileDist[j] = d;           // nearest request of the last second
    g_tileReq[j] = now;
    st = g_tileState[j];
    if (st != 2) {                                                                  // not cut yet: wanted (worker), ask again later
        if (st == 0) { g_tileState[j] = 1; SetEvent(g_workEv); }
        hd->status = C3H_ST_PENDING;
    } else if (!g_tileSent[j]) {                                                    // first answer after cutting: the tile's chunks
        C3hLayout* lay = (C3hLayout*)arena; C3hLayoutEntry* e = (C3hLayoutEntry*)(lay + 1); uint32_t* sl = TileSlotBuf((int)j), n, i;
        n = TileSlots((int)j, sl);
        for (i = 0; i < n; i++) { e[i].index = sl[i]; e[i].info = g_info[sl[i]]; }
        lay->n = n; hd->resp_size = (uint32_t)(sizeof *lay + (size_t)n * sizeof *e); hd->status = C3H_ST_LAYOUT;
        g_tileSent[j] = 1; free(sl);
    } else if (g_chunks[c].blob[l].n) {                                             // in memory
        memcpy(arena, g_chunks[c].blob[l].p, g_chunks[c].blob[l].n); hd->resp_size = (uint32_t)g_chunks[c].blob[l].n;
        g_blobUse[s] = now; g_ramHits++;
    } else if (g_off[s] && (IsFine((int)j, l) ? g_tileFine[j] : g_tileFile[j])) {    // in one of the tile's cache files
        HANDLE h = IsFine((int)j, l) ? g_tileFine[j] : g_tileFile[j]; uint32_t n = g_info[c].bytes[l]; DWORD got = 0; OVERLAPPED o;
        memset(&o, 0, sizeof o); o.Offset = (DWORD)g_off[s]; o.OffsetHigh = (DWORD)(g_off[s] >> 32);
        if (n > hd->arena_size || !ReadFile(h, arena, n, &got, &o) || got != n) {
            hd->status = -1; sprintf(hd->resp_msg, "chunk %u lod %d: cannot read %u bytes from the cache file (%lu)", c, l, n, GetLastError());
        } else {
            C3hChunk* ch = (C3hChunk*)arena; C3hPart* p = (C3hPart*)(ch + 1); uint32_t k;
            for (k = 0; k < ch->n_parts; k++) if (p[k].texture >= 0) p[k].texture = (uint32_t)p[k].texture < g_tileNTex[j] ? g_tileTexMap[j][p[k].texture] : -1;
            hd->resp_size = n; g_cacheHits++;
            if (MemRoom(n)) {                                                       // keep it: asked again (LOD back) -> from memory
                uint8_t* m = malloc(n);
                if (m) { memcpy(m, arena, n); g_chunks[c].blob[l].p = m; g_chunks[c].blob[l].n = n; g_ramChunks += n; g_blobUse[s] = now; }
            }
        }
    } else if (g_info[c].bytes[l] && IsFine((int)j, l) && g_fineState[j] != 2) {    // its fine part was let go far away: cut it again
        if (g_fineState[j] == 0) {
            if (now - g_fineWant[j] > 1000 || d < g_fineDist[j]) g_fineDist[j] = d;
            g_fineWant[j] = now; SetEvent(g_workEv);
        }
        hd->status = C3H_ST_PENDING; g_finePending++;
    } else hd->status = C3H_ST_EMPTY;
    LeaveCriticalSection(&g_tileLock);
}

// Own private memory into the shared header once a second, for the mod's performance overlay (on its own thread, so it stays
// current while the main loop is busy, e.g. reading a landscape at OPEN).
static DWORD WINAPI MemReportThread(LPVOID p) {
    C3hHeader* hd = (C3hHeader*)p;
    for (;;) {
        PROCESS_MEMORY_COUNTERS pc; pc.cb = sizeof pc;
        if (K32GetProcessMemoryInfo(GetCurrentProcess(), &pc, sizeof pc)) hd->helper_private_mb = (uint32_t)(pc.PagefileUsage >> 20);
        Sleep(1000);
    }
    return 0;
}

int main(int argc, char** argv) {
    DWORD pid = 0; char name[64], logp[MAX_PATH] = ""; int i;
    HANDLE map, evReq, evDone, game; C3hHeader* hd; uint8_t* arena;
    for (i = 1; i + 1 < argc; i++) {
        if (!strcmp(argv[i], "--pid")) pid = (DWORD)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--log")) strncpy(logp, argv[++i], sizeof logp - 1);
    }
    if (logp[0]) g_log = fopen(logp, "w");
    InitializeCriticalSection(&g_texLock); InitializeCriticalSection(&g_tileLock); InitializeCriticalSection(&g_texFileLock); InitializeCriticalSection(&g_prefLock);
    g_workEv = CreateEventA(NULL, FALSE, FALSE, NULL);
    MemInit();
    Log("c3helper %s, 64-bit=%d, pid arg %lu; memory: up to %llu MB while %llu MB stay available for the game and Windows (textures up to %llu MB)",
        __DATE__, (int)(sizeof(void*) == 8), (unsigned long)pid, (unsigned long long)(g_ramCap >> 20), (unsigned long long)(g_ramReserve >> 20), (unsigned long long)(g_texBudget >> 20));
    if (!pid) { Log("no --pid"); return 2; }
    _snprintf(name, sizeof name, "Local\\c3h_%lu_shm", (unsigned long)pid);  map = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, name);
    _snprintf(name, sizeof name, "Local\\c3h_%lu_req", (unsigned long)pid);  evReq = OpenEventA(EVENT_ALL_ACCESS, FALSE, name);
    _snprintf(name, sizeof name, "Local\\c3h_%lu_done", (unsigned long)pid); evDone = OpenEventA(EVENT_ALL_ACCESS, FALSE, name);
    game = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!map || !evReq || !evDone) { Log("cannot open shared objects (map %p req %p done %p, err %lu)", map, evReq, evDone, GetLastError()); return 3; }
    hd = (C3hHeader*)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (!hd || hd->magic != C3H_MAGIC || hd->version != C3H_VERSION) { Log("shared header mismatch (%p)", (void*)hd); return 4; }
    arena = (uint8_t*)hd + hd->header_size;
    CloseHandle(CreateThread(NULL, 64 * 1024, MemReportThread, hd, 0, NULL));
    hd->helper_ready = 1;
    Log("serving (arena %u MB, game handle %p)", hd->arena_size >> 20, game);
    for (;;) {
        HANDLE hs[2]; DWORD w; int n = 0;
        hs[n++] = evReq; if (game) hs[n++] = game;
        w = WaitForMultipleObjects(n, hs, FALSE, 5000);
        if (w == WAIT_OBJECT_0 + 1) { Log("game exited"); break; }
        if (w != WAIT_OBJECT_0) continue;
        if (hd->done_seq == hd->req_seq) continue;
        hd->status = 0; hd->resp_size = 0; hd->resp_msg[0] = 0;
        switch (hd->req_type) {
        case C3H_REQ_OPEN: {
            char dir[sizeof hd->req_path]; memcpy(dir, hd->req_path, sizeof dir); dir[sizeof dir - 1] = 0;
            Log("OPEN %s", dir);
            hd->status = OpenLandscape(dir, hd->resp_msg);
            if (hd->status == 0) {
                C3hLandscape L; uint32_t nc = g_lazy ? g_nextExtra : g_nchunks; size_t need = sizeof L + (size_t)nc * sizeof(C3hChunkInfo);
                memset(&L, 0, sizeof L);
                L.tiles_x = g_tx; L.tiles_y = g_ty; L.tile_size = g_tile; L.chunks_per_tile = g_cpt; L.n_chunks = nc; L.n_textures = g_lazy ? g_texCap : g_ntex;
                L.n_lods = LODS; L.lod_cell[0] = 0; L.lod_cell[1] = 8; L.lod_cell[2] = 24; L.lod_cell[3] = 72;   // typical (per tile it varies)
                L.max_chunks = g_lazy ? g_cap : g_nchunks;
                if (need > hd->arena_size) { hd->status = -1; sprintf(hd->resp_msg, "chunk table too large"); }
                else { EnterCriticalSection(&g_tileLock); memcpy(arena, &L, sizeof L); memcpy(arena + sizeof L, g_info, (size_t)nc * sizeof(C3hChunkInfo)); LeaveCriticalSection(&g_tileLock); hd->resp_size = (uint32_t)need; }
            }
            Log("OPEN -> %d: %s", hd->status, hd->resp_msg);
            break; }
        case C3H_REQ_CHUNK: {
            int c = hd->req_arg[0], l = hd->req_arg[1];
            if (c < 0 || (uint32_t)c >= g_nchunks || l < 0 || l >= LODS) { hd->status = -1; sprintf(hd->resp_msg, "bad chunk %d lod %d", c, l); break; }
            if (g_lazy) { ServeLazy(hd, arena, (uint32_t)c, l); break; }
            if (!g_chunks[c].blob[l].n) { hd->status = 1; break; }
            memcpy(arena, g_chunks[c].blob[l].p, g_chunks[c].blob[l].n); hd->resp_size = (uint32_t)g_chunks[c].blob[l].n;
            break; }
        case C3H_REQ_TEXTURE: {
            int l = hd->req_arg[1]; size_t n;
            if (l < 0) l = 0; if (l >= LODS) l = LODS - 1;
            {   int id = hd->req_arg[0], drop = (id >= 0 && (uint32_t)id < g_ntex && g_texDrop[id][l] != 0xff) ? g_texDrop[id][l] : kTexLod[l];
                n = MakeTexture(arena, hd->arena_size, id, drop, hd->resp_msg); }
            if (!n) { hd->status = -1; Log("TEXTURE %d: %s", hd->req_arg[0], hd->resp_msg); }
            hd->resp_size = (uint32_t)n;
            break; }
        case C3H_REQ_STATS: {
            {   MEMORYSTATUSEX ms; ms.dwLength = sizeof ms; GlobalMemoryStatusEx(&ms);
                snprintf(hd->resp_msg, sizeof hd->resp_msg,
                    "memory: chunks %llu MB + textures %llu MB (max %llu MB, available %llu MB, reserve %llu MB); answers from memory %u, from cache files %u, "
                    "loaded ahead %u chunks %u textures, let go %u chunks %u textures; tiles cut %u, with cache file %u, dropped %u (%llu MB without file); "
                    "slots %u of %u; textures %u; reading tile %d; disk: cache %.1f GB (others %.1f GB), deleted %u fine parts %u tiles %u landscapes, %u answers waited for a fine part",
                    (unsigned long long)(g_ramChunks >> 20), (unsigned long long)(g_texCacheBytes >> 20), (unsigned long long)(g_ramCap >> 20),
                    (unsigned long long)(ms.ullAvailPhys >> 20), (unsigned long long)(g_ramReserve >> 20), g_ramHits, g_cacheHits,
                    g_aheadLoaded, g_texAhead, g_ramEvicted, g_texEvicted, g_tilesRead, g_tilesCached, g_tilesDropped, (unsigned long long)(g_lazyBytes >> 20),
                    g_lazy ? g_nextExtra : g_nchunks, g_lazy ? g_cap : g_nchunks, g_ntex, g_busyTile,
                    g_diskThis / 1073741824.0, g_diskOthers / 1073741824.0, g_delFine, g_delAll, g_delOther, g_finePending);
                hd->resp_msg[sizeof hd->resp_msg - 1] = 0; }
            break; }
        case C3H_REQ_PREFETCH: {                                    // the mod's list of what it will probably want soon (replaces the last)
            uint32_t n = ((const C3hPrefetch*)arena)->n;
            if (n > C3H_MAX_PREFETCH) n = C3H_MAX_PREFETCH;
            if (!g_lazy) break;
            g_camX = hd->req_arg[0]; g_camY = hd->req_arg[1];       // camera (world metres) and what the mod may want around it
            if (hd->req_arg[3] > 0) g_needR = hd->req_arg[3];
            MemoryBarrier(); g_camKnown = 1;
            EnterCriticalSection(&g_prefLock);
            g_pref = realloc(g_pref, ((size_t)n + 1) * sizeof *g_pref);
            memcpy(g_pref, arena + sizeof(C3hPrefetch), (size_t)n * sizeof *g_pref); g_npref = n; g_prefGen++;
            LeaveCriticalSection(&g_prefLock);
            SetEvent(g_workEv);
            break; }
        case C3H_REQ_QUIT:
            Log("QUIT");
            hd->done_seq = hd->req_seq; SetEvent(evDone);
            return 0;
        default:
            hd->status = -1; sprintf(hd->resp_msg, "unknown request %u", hd->req_type);
        }
        MemoryBarrier();
        hd->done_seq = hd->req_seq;
        SetEvent(evDone);
    }
    hd->helper_ready = 0;
    return 0;
}
