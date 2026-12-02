// c3h_proto.h - shared-memory protocol between the 32-bit Condor 3 mod (d3dx.dll) and the 64-bit helper (c3helper.exe).
// Both sides include this file; keep it free of pointers and of types whose size differs between 32 and 64 bit.
// condor3-mod compiles this file and src/c3h_client.c straight from this repo (git submodule); C3H_VERSION is checked at runtime.
//
// Objects (all in the same CrossOver bottle / Windows session, <pid> = process id of Condor.exe, decimal):
//   file mapping  Local\c3h_<pid>_shm    C3hHeader at offset 0, arena at offset C3H_HEADER_SIZE
//   event         Local\c3h_<pid>_req    auto-reset: the mod signals it after writing a request
//   event         Local\c3h_<pid>_done   auto-reset: the helper signals it when the answer is complete
// One request at a time: the mod writes req_*, increments req_seq, signals _req and waits for _done with done_seq == req_seq.
#ifndef C3H_PROTO_H
#define C3H_PROTO_H
#include <stdint.h>

#define C3H_MAGIC        0x48334343u     /* 'CC3H' */
#define C3H_VERSION      7u
#define C3H_HEADER_SIZE  4096u
#define C3H_ARENA_SIZE   (48u << 20)     /* answer buffer; also limits the size of one chunk / texture */

enum {
    C3H_REQ_OPEN    = 1,   // req_path = landscape folder; answer = C3hLandscape + C3hChunkInfo[n_chunks]
    C3H_REQ_CHUNK   = 2,   // req_arg = {chunk index, lod, distance from the camera in m (priority of the tile read)};
                           // answer (status 0) = C3hChunk + C3hPart[] + vertices + indices; see C3H_ST_* for the other answers
    C3H_REQ_TEXTURE = 3,   // req_arg = {texture id, lod};   answer = a complete .dds file (lod = mip levels dropped)
    C3H_REQ_STATS   = 4,   // answer: text in resp_msg
    C3H_REQ_QUIT    = 5,
    C3H_REQ_PREFETCH = 6   // the mod writes C3hPrefetch + C3hPrefetchItem[n] into the arena first: chunks it will probably want soon
                           // (nearest first; replaces the previous list). The helper loads them into memory in the background.
                           // req_arg = {camera x, camera y, camera z (world metres), radius the mod may want (view range + look-ahead)}:
                           // the helper deletes cache files far from the camera (never within that radius + 5 km)
};

// status of a CHUNK answer
enum {
    C3H_ST_OK      = 0,    // the chunk
    C3H_ST_EMPTY   = 1,    // this chunk has nothing at this LOD: never ask again
    C3H_ST_PENDING = 2,    // big landscapes: the tile is being read in the background, ask again later (nothing else changes)
    C3H_ST_LAYOUT  = 3     // big landscapes: the tile was read for the first time and its chunks are known now. Answer = C3hLayout +
                           // C3hLayoutEntry[n]: new chunk infos for indices of this tile (dense parts are split into new indices
                           // >= the OPEN n_chunks, up to C3hLandscape.max_chunks). Apply them, then choose again.
};

#pragma pack(push, 4)
typedef struct C3hHeader {
    uint32_t magic, version, header_size, arena_size;
    volatile uint32_t helper_ready;     // helper: 1 = serving requests
    volatile uint32_t req_seq;          // mod: incremented after a request was written
    volatile uint32_t done_seq;         // helper: set to req_seq when the answer is complete
    uint32_t req_type;
    int32_t  req_arg[4];
    char     req_path[512];             // OPEN: landscape folder as a Windows path (e.g. C:\Condor3\Landscapes\OrlyDemo)
    int32_t  status;                    // 0 = ok, 1 = ok but empty (CHUNK: this chunk has nothing, never ask again), < 0 = error
    uint32_t resp_size;                 // valid bytes in the arena
    char     resp_msg[512];
    volatile uint32_t helper_private_mb; // helper: its own private memory in MB, about once a second (0 = an older helper). The mod
                                         // cannot read it itself: from a 32-bit process every way to ask stops at 4 GB.
} C3hHeader;

#define C3H_MAX_LOD 4

typedef struct C3hLandscape {
    uint32_t tiles_x, tiles_y;          // landscape size in tiles (from the .trn header)
    float    tile_size;                 // metres (64 * cell size)
    uint32_t chunks_per_tile;           // chunks along one tile side
    uint32_t n_chunks;                  // C3hChunkInfo entries that follow
    uint32_t n_textures;                // big landscapes (lazy tiles): an upper bound (texture files found + spare), ids are
                                        // assigned as tiles are read
    uint32_t n_lods;                    // LOD levels available for every chunk (0 = full detail)
    float    lod_cell[C3H_MAX_LOD];     // typical vertex clustering cell per LOD (0 = a detail set); per chunk: C3hChunkInfo.err
    uint32_t max_chunks;                // chunk indices that can ever be used (>= n_chunks; more when tiles read later get split)
} C3hLandscape;

typedef struct C3hChunkInfo {
    int16_t  tile_x, tile_y;            // Condor tile (x counts west, y north)
    uint16_t cx, cy;                    // chunk corner within the tile on the finest grid (chunks_per_tile << 4 per side; chunks vary in size)
    float    min[3], max[3];            // AABB in the tile-centred frame of the vertices (x west, y north, z = altitude)
    uint32_t bytes[C3H_MAX_LOD];        // answer size per LOD (0 = empty)
    uint32_t tris[C3H_MAX_LOD];
    float    err[C3H_MAX_LOD];          // geometric error per LOD in metres (detail sets: from the source level; clustering: cell / 2)
    int8_t   level[C3H_MAX_LOD];        // what each LOD is: > 0 = real export data of that 3D-tiles level (finest level in it),
                                        // 0 = real full detail of unknown level (no Autogen/lods.txt), -1 = generated (clustering)
} C3hChunkInfo;

typedef struct C3hPrefetch { uint32_t n; } C3hPrefetch;                   // followed by C3hPrefetchItem[n]
typedef struct C3hPrefetchItem { uint32_t chunk; int32_t lod; float dist; } C3hPrefetchItem;
#define C3H_MAX_PREFETCH 2048

typedef struct C3hLayout { uint32_t n; } C3hLayout;                       // followed by C3hLayoutEntry[n]
typedef struct C3hLayoutEntry { uint32_t index; C3hChunkInfo info; } C3hLayoutEntry;

typedef struct C3hChunk {
    int16_t  tile_x, tile_y;
    uint32_t lod;
    uint32_t n_parts, n_verts, n_indices;
} C3hChunk;                             // followed by C3hPart[n_parts], C3hVertex[n_verts], uint32_t[n_indices]

typedef struct C3hPart {
    uint32_t first_vertex, vertex_count, first_index, index_count;   // indices are absolute vertex numbers of the chunk
    int32_t  texture;                   // texture id (C3H_REQ_TEXTURE), -1 = none
    float    color[4];
    float    params[3];                 // spec, shiny, env
    char     name[32];                  // object name (ShortString content, NUL terminated)
} C3hPart;

typedef struct C3hVertex { float pos[3], normal[3], uv[2]; } C3hVertex;   // = C3D vertex (32 bytes)
#pragma pack(pop)

#endif
