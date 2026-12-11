# The XIP cache model: what demo1 misses in PSRAM

`make xip-model QUINCE_PAK=...` runs demo1 on SIMMER with a model of
the RP2350's XIP cache watching every load, store and fetch. It reports
which PSRAM data the timed frames miss, which functions miss it, and
what moving a region into SRAM would save. M5 uses it to choose its
changes and to show what each one did (`docs/ROADMAP.md`).

## Why the cache matters

QUINCE's code, its stack and its small statics are in SRAM, which costs
nothing extra to read. Quake's big data is not: the hunk (the map, the
models, the polygons) and the pool's buffers sit in the 8 MB PSRAM.
PSRAM is read through the XIP cache (RP2350 datasheet, section 4.4.1).
That cache is 16 KB, two ways of 1024 sets, with 8-byte lines, and the
kernel's flash code shares it. A miss stalls the core while the QMI
fills the line: about 70 cycles, as pectinos's `SUGARTEST SPEED`
measured it (41 when the fill follows on from the one before). A frame
touches hundreds of KB of PSRAM, so little stays in the cache from one
frame to the next. What counts is how many lines a frame touches.

## How it works

- **`tools/xipmodel.c`** is a QEMU plugin, our own. It follows the
  same rules as pectinos's `tools/xip/layout.c`: two ways, LRU,
  write-back, write-allocate, and flash and PSRAM in one cache. The
  flash goes through a layout file, so the kernel's code sits where the
  board's kernel puts it, and code only SIMMER has touches no cache.
  Unlike `layout.c`, it counts only between two program addresses:
  `qbench_frames_begin` (`lib/qbench.c`, which `quake/cl_demo.c` calls
  where Quake starts the timedemo's clock, after the load) and
  `CL_FinishTimeDemo`. It also keeps each PSRAM line's misses, and the
  read misses by (PC, 64-byte block). `layout.c` names every program PC
  "program" (zigphroid/pectinos#3065).
- **The .JAM** is CANNER's build with `-DQUINCE_XIPMAP`. After the
  timedemo, `lib/qxipmap.c` prints where the data sat: each lump of the
  map from the world model's pointers, the hunk's and the model cache's
  blocks (`quake/zone.c`'s `qxipmap_hunk`), the pool's blocks
  (`lib/qxipmap.c`'s wrapper round compat's malloc) and the PSRAM statics. It is printed after
  the window closes, so it costs the frames nothing. The functions' code
  sits a little apart from the plain build's, and the data where the
  plain build has it.
- **`tools/xipmodel.py`** makes the layout from the two kernels' maps.
  It runs SIMMER at `-icount shift=3`, so a run is the same each time,
  with a fresh card holding the pak, and types `QUINCE /TIMEDEMO DEMO1`.
  Then it folds the counts by those regions and by the .JAM's
  functions.

A run takes about a minute. Each `XIP_SRAM` name adds another cache to
the same run, in which that region is SRAM:

```
make xip-model QUINCE_PAK=~/quake/id1/pak0.pak
make xip-model QUINCE_PAK=... XIP_SRAM="surfaces nodes+planes+leafs polygons"
```

The names are the report's first table. `+` joins regions into one
what-if. The report is `build/xipmodel/report.txt`.

## Reading it

- **Cycles** are fills at 70 and write-backs at 56, beyond a hit. These
  are the model's cycles, not the board's. The board chains a fill onto
  the one before it at 41 when it is the next line and comes soon, so
  data read in order (the polygons' vertices, the alias models' frames)
  costs less on the board than here. Data reached by pointer (nodes,
  surfaces) costs about what the model says. The ms a frame is those
  cycles at 144 MHz: what the stalls would take if nothing overlapped
  them.
- **`polygons`** is the hunk's unnamed blocks: mostly the world's
  `glpoly_t`s, which `gl_rsurf.c` allocates one per surface. **`alias-models`**
  is the model cache. **`kernel heap`** is PSRAM below the hunk: QUINCE's
  `.pbss` statics and the kernel's own blocks. Compat's `FILE`s and their
  4 KB buffers are `malloc` blocks, in its row.
- **A what-if is an upper bound.** It costs the SRAM the report names,
  and CANNER's build has about 6 KB to spare (LOG 2026-12-10). It says which data is
  worth making smaller or touching less, not what to move.
- **Compare within one pin.** The kernel's layout moves the flash
  misses, and the client's interpolation follows the clock, so SIMMER's
  frames are not the board's frame for frame.

## demo1 at M5's start

Main at `7ae8078` (pin `20978ee`), 969 timed frames: 12.46 M PSRAM read
misses, 0.76 M write misses, 2.04 M flash misses and 1.70 M write-backs.
That is 1,163 Mcycles, 8.3 ms a frame at 144 MHz. Inferred: about a
quarter of the board's 28.85 ms CANNER frame. Only about 3% of the
frame's data accesses go to PSRAM, but a quarter of those miss.

| data | read misses | | function | read misses |
|---|---|---|---|---|
| polygons | 23.3% | | `R_RecursiveWorldNode` | 17.6% |
| surfaces | 17.6% | | `glDrawArrays` | 15.4% |
| nodes | 14.2% | | `GL_DrawAliasFrame` | 13.6% |
| alias-models | 13.8% | | `RecursiveLightPoint` | 7.1% |
| cl_entities | 7.8% | | `R_RenderDynamicLightmaps` | 7.0% |
| particles | 6.8% | | `R_DrawParticles` | 6.6% |
| planes | 5.1% | | `BoxOnPlaneSide` | 5.5% |
| leafs | 3.1% | | `CL_RelinkEntities` | 4.9% |

| in SRAM | saves | SRAM it takes |
|---|---|---|
| surfaces | 18.0% | 453 KB |
| nodes, planes, leafs, marksurfaces | 20.3% | 285 KB |
| polygons | 22.0% | 1,016 KB |
| alias-models | 12.8% | 2,494 KB |
