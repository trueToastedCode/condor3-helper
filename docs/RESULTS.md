# Measurements (Mac, CrossOver 64-bit bottle, DXVK, RX 5700 XT; 2026-11-20)

"private" = committed private memory of the 32-bit Condor.exe (the `vm` remote command of the mod), i.e. what fills the 4 GB address space.
Flight: Free flight at Orly-06, glider at the runway start unless noted.

## In flight, at the start position
| landscape | autogen on disk | game alone (vanilla) | with streaming (helper) |
|---|---|---|---|
| OrlyNoAG (OrlyDemo without autogen) | 0 | 688 MB | - |
| OrlyDemo (12 autogen tiles) | 547 MB C3D + 336 MB DDS | 2253..2291 MB | 885 MB |
| OrlyDense (same, autogen density x3, `tools/make_dense.py`) | 1642 MB C3D + 336 MB DDS | **crashes** right after "ENTERED SIMULATION" (2.7 GB committed during load, largest free block 489 MB) | 1280..1295 MB |

Streaming at the start position: 176 of 192 chunks resident (12-13 at LOD 0 up to 2 km, ~41 at LOD 1 up to 5 km, ~122 at LOD 2 up to 12 km).
The helper (64-bit) holds OrlyDemo in about 1.5 GB (all LODs), OrlyDense in about 4 GB; opening takes 12 s / 36 s.

## Jump test (scripts/viewshots.sh with 6 positions ~20 km apart, 4 s each; one round = 6 jumps, ~420 chunk loads)
Extreme on purpose: every jump replaces nearly all autogen chunks and the game's own terrain texture LODs.

| run | start | after round 1 | round 2 | round 3 |
|---|---|---|---|---|
| vanilla OrlyDemo | 2253 MB | 2963 MB | 3898 MB | 3907 MB (only 110 MB address space left) |
| vanilla OrlyNoAG (no autogen at all) | 688 MB | 820 MB | 965 MB | |
| streaming OrlyDemo (final build) | 933 MB | 1069 MB | 1195 MB | |
| streaming OrlyDense (final build) | 1311 MB | 1517 MB (pools fill) | 1645 MB (largest free block 1.8 GB) | |
| streaming OrlyDense (before the upload/pool fixes) | 1295 MB | 1604 MB | 1852 MB | 2101 MB (still running) |

Not verified yet: the building collision of streamed chunks (the full-detail chunk under the glider keeps its CPU copy and gets the real
tile number, exactly what the game's collision test reads; a teleport test only produced a G-force crash). Not run on native Windows yet.

The growth that remains with streaming is the same as without any autogen: it comes from the game's own terrain texture streaming under
CrossOver (the new 16 MB blocks contain bytes of `Textures/tXXYY.dds`), not from the autogen path. The autogen path itself had three
leaks, all fixed and verified one by one:
1. chunk answers and textures copied into `malloc` memory: Wine's C heap grows in 16 MB segments and never returns them -> `VirtualAlloc`.
2. textures created/destroyed per chunk fragment DXVK's memory -> texture pool by shape (all atlas pages of one LOD have the same shape).
3. vertex/index buffers of every size -> buffer pool in size classes; uploads through our own staging ring (Map + Copy) instead of
   UpdateSubresource / initial data.
Checks: the game's destructor releases VB/IB/input layout (refcount 0 after free), our texture references are the only ones left.

## Look
Screenshots with the game's own autogen and with streaming are indistinguishable at the start, 2 km behind at 400 m and 5 km behind at
700 m (`postfx/shots/off_*.png` / `on_*.png` in the game folder). Close views show the 3D buildings and trees, lit like before.

# Oahu, a big landscape (Windows 10, i5-7500 4 cores, 16 GB, RX 5700 XT, game and landscape on a hard disk; 2026-12-01)
69 autogen tiles (lazy mode), 22.7 GB of C3D (L20/L19 near Wheeler, up to 34.8 M vertices and 1.36 GB per tile), 12353 textures (33 GB).

Before (protocol v4): fixed 4 x 4 chunks per lazy tile, so dense chunks of 50-219 MB did not fit the 48 MB arena and were dropped
(361 "too large" lines in one flight: missing buildings); texture ids stopped at 4096 (white autogen); a tile was cut inside the
request (25 s for 9 6, streaming stopped meanwhile) and dropped again above 1.5 GB, so the same tiles were read again and again; every
texture file served stayed in the helper. The game froze for 1.6-4.2 s again and again (stream thread waiting for the helper, pagefile
peak 11 GB).

After (v6: split dense chunks, background cutting at low disk priority, cache files, all texture ids, memory cache sized by the RAM
that is free, look-ahead):
- First visit: tile 9 6 cut in 28 s in the background -> 150 chunks (45 splits), cache file 2.1 GB written in 24 s; the mod streamed
  the other tiles meanwhile. Nothing dropped. At Wheeler 343 chunks, 23.6 M triangles resident, 60 fps, 32-bit process 1.5 GB
  committed. 6070 texture ids in use at the mountain spot (white before).
- Next flights: OPEN with 31-50 tiles from cache files in 0.3-0.5 s (every chunk known at once).
- Cache files: 50 tiles 14.5 GB for 14.3 GB of their C3D (ratio 1.0).
- Helper memory with Firefox and Docker open: 2.2-3.6 GB (available memory stays at the 3.3 GB reserve, it gives back the rest).
- "Flight" test: frozen glider moved 60 m/s for 3 minutes from Wheeler to the Waianae ridge (11 km, climbing to 1480 m), ~10800 frames:
  17-19 frames over 30 ms, at most one of them with streaming work over half the frame. Left:
  - the game's own terrain window refresh when a tile boundary is crossed (~240 ms, "Cache threads started ... Landscape refresh
    stopped" in Logs/Logfile.txt; also with almost no autogen, `range 1000`),
  - one ~410 ms frame at the same place in every run, in the frame where one particular chunk (5637 KB answer) goes live; the mod's
    own work in that frame is under 2 ms, so the time is spent inside the game once the model is in its list (draw or collision
    test). Not found yet; with `range 1000` it does not happen.
  - ~4 s at the very start of every flight, also without our streaming work (stream thread idle): the game's start.

## Bounded cache (v7: coarse and fine cache files, deleted by distance while flying)
- Split of the cached bytes (50 Oahu tiles): L19/L20 13.1 GB (90 %), L18/L17/generated 1.5 GB. Tile 9 6: 1966 MB fine, 92 MB coarse.
- Jump test (test settings: fine parts deleted beyond 25 km, whole tiles beyond 40 km): at Wheeler 12.8 GB; jump ~46 km away: within
  seconds 18 fine parts and 29 whole tiles were deleted, cache 5.3 GB; back at Wheeler the tiles came back (tile 8 6: only its fine
  part cut again, 1019 MB; 9 6 cut completely), 63 L20 and 102 L19 chunks resident again; 258 answers waited for a fine part meanwhile.
- With the defaults (30 / 60 km) Oahu is mostly within reach: 12.4 GB after Wheeler -> Waianae ridge (2.1 GB coarse, 10.3 GB fine).
- Cutting a dense tile needs ~3x its source files in memory for a while: the helper now gives back its own cache first (up to 2.2 GB
  before tile 5 5), so the game's memory is not paged out for it.
- Remaining slow frames are the same as before: the game's terrain refresh (~250 ms), and 350-560 ms while a dense tile is cut or
  a particular chunk goes live; after a jump, while ~20 tiles are cut and written at once, up to ~1 s.

## Micro stutters in turns (autopilot flight, 2026-12-02; cache on the NVMe SSD, Firefox / Docker open)
Test: `scripts/stutterflight.ps1` (mod repository): from 700 m above Wheeler, autopilot 120 km/h, 2 min straight 150 deg towards
Pearl City, 1 min circle right with 25 deg bank, 1 min straight 330 deg; `frames on` (phases per frame, draw calls, VRAM, profiler).
60 fps with vsync throughout; the "freezes" were single frames of 30-60 ms (2-4 refreshes showing the same image), the fps counter
hardly moves. Flying straight was already smooth; they came in turns.
- Found (one step at a time): not the streaming (0 ms streaming work in those frames, stream thread idle), not the simulation (the
  glider moved exactly as far as it should every frame). With `nogpu 1` (our buildings not drawn) the same flight had no slow frame.
  Our buildings held ~4.1 GB of VRAM (2.4 GB textures: every LOD at full 2048 size; 1.6 GB buffers), the process 6.3 of a 7.0 GB
  budget; Windows took out what was not drawn recently (VRAM 6.3 -> 4.3 GB looking one way) and paged it back in when turning
  (frozen 90 deg turns: 56-373 ms in the scene). And the game re-sorts the object lists of every terrain tile that comes into view
  when the camera moved > 10 m since it was last drawn (FUN_0076EBEB), with an O(n^2) insertion sort through TList.Get/Put and a
  compare callback (FUN_004B14C4): 20-300 lists, 4 000-78 000 items, up to ~90 ms in one frame.
- Fixes: textures of LOD 1 / 2+ without their 1 / 2 finest mips (`texmip`, 2.4 -> 1.3 GB), buildings created with the highest
  eviction priority (`evict`), the two hot sorts replaced by a merge sort of the float keys (frozen 90 deg turns: 86-108 ms -> no
  frame over 30 ms).
- Result, frames over 30 ms per phase of the flight (before -> after): straight 1 -> 0-1 (plus the game's landscape refresh, one
  130-150 ms update frame ~2.5 min in, also with `nogpu 1`), circle 35-45 -> 0-3, straight back ~12 -> 1. What is left is a single
  late frame now and then (GPU, 20-25 ms in Present) and, when other programs claim GPU memory (VRAM of the process dropped to 3.9 GB
  in one run), a burst of late frames until it comes back.

## Landscape refresh hitch (autopilot flight and frozen 2.5 km jumps, 2026-12-02)
Every few km the game's main thread rebuilds the terrain window (FUN_006D6xxx, stages timed with instrument points after each
call): Land.Refresh 0x75EF8C 50-58 ms (800 CreateBuffer calls, 22 ms; 105 000 `Copy()` of small float arrays, 118 MB, through the
game's FPU `Move`), Thermals.AfterTesselate 10-20 ms (a linear "thermal of this source exists?" scan per new source), MiddleClouds
11 ms (two `TBitmap.ScanLine` per row, each one a `GdiFlush` system call), then in the same frame's world update the first update
of ~170 new thermals with 25-80 cloud creations (7-25 ms) and a full update of all ~3 000 thermals forced by the byte 0x7D971C
(~15 ms). The refresh frame: 117-137 ms.
- Fixes (mod, same results built): terrain buffers recycled by size class (CreateBuffer 22 -> 4.5 ms), the arrays copied into the
  old ones when length and reference count allow (no alloc/free), `Move` = memmove, a hash set for the thermal lookup, the GdiFlush
  calls inside MiddleClouds after the first one skipped, and ~2 ms per frame budgets for the new thermals' first updates, their
  clouds, and the forced updates (the rest a few frames later).
- Result: refresh 41-55 ms, refresh frame 60-75 ms (update after the refresh 17-40 -> 5 ms). A 4-minute flight at 180 km/h
  (`frames on`, profiler off for half of it): the two refresh frames (65, 72 ms), the airport frame (43 ms), otherwise 60 fps.
- Airports: Kaneohe's model loads 4 textures on the main thread when it comes into range: 390-410 ms, of which D3DX computing the
  mips of a 2176x1920 32-bit ground texture on the CPU ~150 ms; with GPU mips 210-230 ms, the rest waiting in NtReadFile (hard
  disk; reading the files ahead into the Windows file cache did not help, they were gone again within minutes on this machine:
  c3helper holding 5.4 GB, Docker open). With the airport textures of the landscape kept in memory (read at the first refresh,
  at most 64 MB; Oahu 33 MB) and loaded from there: 33 ms (the .c3d model is still read from disk).
- Measuring note: the sampling profiler used to suspend the render thread for its whole stack walk at normal priority; when the
  sampler got preempted meanwhile the render thread stood still for a scheduler quantum (15-60 ms "slow thermal updates" that did
  not exist without it). It now copies the stack while the thread is suspended and runs at time critical priority.
