# condor3-helper: 64-bit data server for Condor 3 (beats the 32-bit memory limit)

Condor 3 is a 32-bit program: everything it holds must fit into 4 GB of address space. Dense landscapes (photogrammetry
buildings as autogen) fill that quickly, because the game keeps every autogen tile of a 4 x 4 tile window as one model and keeps
each mesh twice (CPU copy + GPU buffer). Measured with `OrlyDemo` (12 autogen tiles, 883 MB on disk): **2.3 GB** in flight, of which
**1.6 GB** is autogen.

This project moves the heavy data out of the game:

- `c3helper.exe` (this repo, **64-bit** Windows program) loads a landscape's complete autogen (`Autogen/oXXYY.c3d` + textures),
  cuts every tile into 4 x 4 chunks (dense ones split further, max 20 MB each) and builds 4 levels of detail, all in 64-bit memory
  (4 tiles in parallel). The levels come from the detail sets of `Autogen/lods.txt` when the landscape has them (tiles2condor_v2 writes
  them from the export's own coarser levels, e.g. L20 / L19 / L17), the remaining ones are vertex clustering (8 m, 24 m, 72 m for
  landscapes without sets). Each level carries its geometric error in metres.
- the mod (`d3dx.dll` of `condor3-mod`, module `src/agstream.c`) switches the game's own autogen loading off, asks the helper for
  the chunks in view range and picks each chunk's level by distance from the camera (3D, altitude counts): real export data of
  level 19 up to 3 km, the tile's coarsest real level (e.g. L17) out to the view range, the generated (clustered) versions only where
  nothing real exists. It turns each answer into a real game model that the game draws with its own shaders. Chunks that move out of
  range are freed. Each chunk tells the mod per LOD whether it is real data of a 3D-tiles level or generated (`C3hChunkInfo.level`).
- big landscapes (more than 64 autogen tiles: native ones like Slovenia3, photo-scenery islands like Oahu with 22.7 GB of C3D) are
  not cut at OPEN: a background thread cuts a tile (low disk priority) the first time one of its chunks is wanted, nearest first,
  and writes it to two cache files `<game>\postfx\agcache\<landscape>\tXXXYYY.c3hc` (chunk table, textures, coarse levels) and
  `tXXXYYY.fine` (3D-tiles level 19 and finer, ~90 % of the bytes), checked against the source files' size and time. Until a tile is
  ready its chunks answer "pending"; then a "layout" answer tells the mod the tile's chunks (dense parts split into extra chunk
  indices, up to `C3hLandscape.max_chunks`). The next flight knows every cached tile at OPEN.
- the cache stays bounded: fine files farther than `cache_fine_km` (30) from the camera and whole tiles farther than `cache_keep_km`
  (60) are deleted while flying (the camera comes with `C3H_REQ_PREFETCH`; never within the mod's range + look-ahead + 5 km); a tile
  wanted again is cut again (only its fine part when the coarse one is still there). At OPEN, caches of landscapes that are gone and
  out-of-date / left-over files go. Last resorts: `cache_gb` (200) for all landscapes, `cache_min_free_gb` (20) free on the disk.
  The settings are read from `<game>\postfx\agstream.txt` at OPEN; `cache_dir` puts the cache into `<cache_dir>\agcache` (e.g. on an
  SSD); where it was is kept in `<game>\postfx\agcache_location.txt`, and when it moves the old one is deleted. Only the helper's own
  files (`*.c3hc`, `*.fine`, `*.tmp`, `lastused`) in its own folders (with a `lastused` mark) are ever deleted.
- memory: being 64-bit, the helper keeps chunk answers and texture files in memory as long as the machine can spare it: it grows
  only while more than `mem_keep_gb` (agstream.txt, default 4 GB) stays available (free memory plus Windows' file cache) for the
  game, Windows and other programs, and gives back the least recently used when it drops below; `mem_max_gb` (default 0 = none)
  caps what it holds. Both are read at every landscape OPEN.
  The mod sends once a second what it will want when the camera is `ahead` metres closer (`C3H_REQ_PREFETCH`); the helper cuts those
  tiles and loads those chunks and their textures before they are asked for.
- the two talk through shared memory in the same CrossOver bottle / Windows session (`include/c3h_proto.h`).

Result with `OrlyDemo`: **~0.9 GB instead of 2.3 GB** in flight, same look (see docs/RESULTS.md).

## Build
    scripts/build.sh            # build/c3helper.exe (64-bit) and build/c3htest.exe (32-bit test client); needs the c3dev Docker image
                                # of condor3-mod (MinGW-w64 has both compilers)
The mod part is built with condor3-mod (`scripts/build_docker.sh`, option `ENABLE_AGSTREAM`, on by default).

## Install
Copy `build/c3helper.exe` next to `Condor.exe` and install the mod's `d3dx.dll` as usual (`scripts/postfx.sh install` /
`scripts\postfx.bat install`). Without `c3helper.exe` the mod leaves autogen to the game.
Settings: `<Condor>\postfx\agstream.txt`. The mod writes it with comments and the defaults on the first start (delete it to get
the defaults back) and reads it again whenever it changes, so distances can be tuned while flying (except `enable`).

| key | default | meaning |
|---|---|---|
| `enable` | 1 | 0 = let the game load autogen itself (restart) |
| `range` | 15000 | no autogen beyond this distance (m, camera to the nearest point of a chunk) |
| `L20`, `L19`, `L18`, `L17` | 1500, 3000, 6000, 12000 | real data of that export level up to this distance, where the tile has a coarser level too; a tile's coarsest real level is kept until `blobs` |
| `blobs` | 15000 | generated (clustered) versions only beyond this distance, where a real coarser level exists |
| `full`, `blob1`, `blob2` | 2000, 5000, 12000 | landscapes without detail sets (old compiler): full detail, then the 8 m / 24 m versions up to these distances, 72 m beyond |
| `budget` | 3 | main-thread streaming work per frame in ms (textures, 4 MB buffer pieces; at least one step per frame) |
| `lodmode` | 2 | 2 = the distances above, 1 = screen-space error with `tol` pixels, 0 = the old fixed ranges `r0`, `r1`, `r2` |

Logs: `<Condor>\postfx\agstream.log` (mod side), `<Condor>\postfx\c3helper.log` (helper). Remote command `ag` (mod's `postfx\cmd.txt`)
prints the streaming state and the frame-time statistics, `vm` the 32-bit address-space use (the automatic `vm` every 10 s is off;
`vm auto on` switches it on). Frames over 30 ms are logged in agstream.log with what streaming did in the tick before
(`slow frame ...`), so stutters can be told apart from the game's own.

## Test without the game
    wine c3htest.exe 'Y:\Condor3\c3helper.exe' 'Y:\Condor3\Landscapes\OrlyDemo'
starts the helper, opens the landscape and fetches every chunk at every LOD and every texture once (checks sizes and indices).

## Files
- `include/c3h_proto.h` protocol (shared with the mod; copy in condor3-mod/src), `src/helper.c` the helper,
  `src/c3h_client.c/.h` 32-bit client (copy in condor3-mod/src), `tools/c3htest.c` test client,
  `tools/make_dense.py` stress-test landscape (autogen density x N).
- `docs/AUTOGEN_RE.md` how the game loads/draws/frees autogen (addresses, object layouts), `docs/RESULTS.md` measurements.
- `re/` Ghidra headless scripts used for the reverse engineering (`re/g.sh <Script.java> <out> args`).
