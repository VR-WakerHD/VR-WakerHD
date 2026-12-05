# Sea room 33 at 90 Hz with every visual feature (2026-12-04)

The owner's requirement (pasted spec "Full Performance Without Sacrificing Visual Quality"): the particle-heavy spot at
sea (sea room 33, the owner's PC logs tonight) at the 90 Hz target with every visual feature on and the original output.
No feature off, no resolution, texture, draw distance, shadow, reflection, water, particle, lighting, post-processing or
stereo reduction. Diagnostic toggles only while profiling. This file maps each part of the spec to evidence and work.

## Where the excess is (measured)

The owner's 22:24 log (build bd09a93-dirty + tonight's fixes), Capped 90, a clean window against a spike window:

| render thread, per pass | clean (89.5 fps, 0 late) | spike (72 fps, 85 late) |
|---|---|---|
| wall (`[perf split]` executed) | 10.56 ms | 13.16 ms |
| CPU (sampler: samples x 4 ms / passes) | 6.05 ms | 8.62 ms |
| off-CPU (headset wait, joins) | 4.51 ms | 4.54 ms |
| joined particle runs a frame | 86 | 105-138 |
| draws a frame (as the game issues them) | 2,868 | 3,181-3,503 |

The whole excess is render-thread CPU, +2.6 ms, growing with the particle load. By function (this binary's symbols): libc
memcpy +0.75 ms (0.27 -> 1.02); command processing (apply_small_regs, execute, execute_one, execute_one_timed) +0.5;
glibc's private lock waits and condition signals +0.26; mutexes +0.13; DrawThread::apply +0.09; the buffer cache's
lookups +0.07; the rest under 0.05 each. A frame needs the render thread under ~10.8 ms a pass (36 windows across four
logs: at or under 10.8 ms SteamVR's half-rate frames stay at 0-4 %; at 11.25-14.4 ms they reach 6-39 %, the ghosting).

## The spec, part by part

| Spec item | Status | Evidence / plan |
|---|---|---|
| CPU: redundant calculations, cached lookups | in progress | 1. Particle runs' per-piece uniform areas sized for 256 pieces (16 KiB a block) while a run averages ~5 pieces: copied whole at each draw (memcpy +0.75 ms). Size them by power-of-two classes of the run's pieces (exact: the shader reads only its pieces). 2. has_camera_projection: done (exact, ~0.15 ms). |
| CPU: lock contention | to measure | glibc private lock waits (`__lll_lock_wait_private`: allocator) +0.15 ms and condition signals +0.11 in spikes: find the allocations on the render thread's draw path (vector growth in DrawThread::add, job buffers) and reuse their storage. |
| CPU: scene traversal, object update loops | to measure | The game thread is not the limit (it waits 3.5-4.9 ms a pass for the render thread in spikes). Its cost matters only on the Quest's shared cores. |
| CPU: multithreading | evidence | The second drawing thread's split broke into 53-71 two-draw spans a frame (fixed: one span a frame, cut-stop). The register-block load at span ends was wrong (verified: 1-450 registers differed) and is off. Remaining: the split's joins 2.1-3.8 ms a frame in spikes while it draws 1.5 ms: to examine whether the joins wait on work the render thread could have overlapped. |
| GPU efficiency | not the limit | GPU busy 29-33 %, 4.4-4.7 ms a frame shown. No GPU work is on the critical path at 90 Hz on this PC. |
| Rendering: per-eye duplication | evidence | Multiview draws both eyes at once for 600-940 draws a frame; 17-71 a frame not two-eye (targets). To examine the 71. |
| Shadow maps, reflections | keep | Not to be reduced. The sun-shadow thread's lock waits (~0.5 ms a frame) to be made cheaper, never turned off. |
| Resource management: uploads, descriptors, pipelines | evidence | Buffer cache 93-96 % hits; kept descriptor sets ~100 % reused; pipelines built 0-2 a window in play. Write-watch faults fixed (our rings never armed). |
| Frame pacing | evidence | Refresh fills and the end-frame thread unchanged (refresh fills stay blocking: the owner's rule). The late frames follow the render thread's time; fixing the CPU excess is the pacing fix. |

## Work order

1. Particle runs' uniform areas by size class (exact). Measure: render-thread memcpy in spikes.
2. Allocations on the render thread's draw path (lock waits). Measure: `__lll_lock_wait_private`, malloc.
3. The split's joins in spikes (why A2 waits 2-4 ms for B's 1.5 ms).
4. Command processing per particle draw (apply_small_regs / execute grow with the particle draws): the particle code
   rewrites whole render states around each quad (the weather defer exists on the Quest only).
5. The 17-71 draws a frame not drawn for both eyes.

Each step is measured in the same spot before the next.

## Results so far

- **Step 1, per-piece areas by size class** (22:31 build): in the spikes the render thread's memcpy 1.02 -> 0.62-0.71 ms a
  pass, its CPU 8.62 -> 7.6-7.8 ms, late frames 53-85 -> 29-33 per 10 s, 1 % low 41-44 -> 46-48 fps, wall 13.2 ->
  11.8-12.4 ms. About 1 ms of the 2.6 ms excess.
- **perf profile of the render thread** (15 s in a spike, `perf record -e cpu-clock --call-graph dwarf`; the call chains
  mostly did not unwind through this LTO build, the self times are exact): processing the game's register writes ~26 %
  (apply_small_regs 7.9, execute 5.2, execute_one_timed 3.8, RegisterBlocks::touch 2.5, held_or_draw 2.2, apply_regs 1.5,
  DrawThread::apply 1.45, Fanout::apply 1.2, classify_draw 0.75); drawing: draw_body 6.4, bind_stage 2.2,
  pack_uniforms_into 1.9, translate 1.7, find_or_create_surface 1.55, gather_indices 1.45, descriptor cache/stage 2.2,
  multiview_draw 1.05; libc 15.7 % (memcpy ~5, mutex trylock/lock/unlock 2.6, malloc 0.7).
- **RegisterBlocks::touch fast path** (22:40 build, exact): a write inside one block already touched returns at once.
- Callers of memcpy and the locks need working call chains: a PC build with frame pointers (`-fno-omit-frame-pointer`,
  diagnostic only) and `perf record --call-graph fp`.

## The render thread with call stacks (perf, frame pointers, 22:48)

`perf record -e cpu-clock --call-graph fp` on the render thread, 15 s in a spike, a diagnostic build with frame pointers
in the runtime (`-DWWHD_FRAME_POINTERS=ON`, off again for play): 9,183 samples, median depth 11. Inclusive:
`gx2::weather_flush` 36.9 % (34.7 % in the joined runs' draws, `draw_stereo`); `scene_thread::begin` 12.4 %, 10 % of it in
memcpy's bulk loop: `DrawThread::begin` -> `ReplayMachine::load()` copies the whole 256 KiB register file into the
scene's drawing thread at each part's start, and each joined particle run ends a part (32-77 parts a frame).

- **Part-start loads by block** (22:54 build): A's machine was the render thread's copy when its last part ended
  (forwarded until then), so `begin` loads only the blocks written since (`gx2::span_blocks`, marked from `finish`)
  plus VGT_PRIMITIVE_TYPE's block (each draw writes that register in place, unmarked: the likely source of the span
  load's 1-450 "differed" counts, harmless, since every draw sets it). A context load or a save state's load since: the
  whole file. `WWHD_VK_PART_BLOCKS=0`: the whole file always. `WWHD_VK_PART_BLOCKS_VERIFY=1`: every such load compared
  with the whole file, VGT_PRIMITIVE_TYPE left out ("part-start block loads checked: N, registers that differed M (last
  first R)"), and the whole file loaded after any difference.

## The render thread's waits (23:00-23:13 builds, not yet measured)

In every drop window the game thread waits for the render thread (3.5-4.9 ms a pass against 0.75-1.7 clean): the render
thread is the bottleneck. Its 13.2 ms a pass in a spike is 8.6 ms of its own CPU and 4.5 ms waiting, and the waiting
does not shrink with the load: much of it is the joins with the scene's drawing thread (2-4 ms a frame in spikes) while
that thread draws ~1.5 ms.

- **Joined particle runs on the scene's thread** (23:00): `scene_thread::draw` hands a PiecesDraw run whole (the run and
  the variants pieces_accept chose, copied with a `kDrawPieces` job) instead of ending the part. `WWHD_VK_PIECES_ON_THREAD=0`
  as before. Log: "joined particle runs drawn on the scene's thread".
- **Register writes forwarded packed** (23:06): consecutive writes in one `kRegsPacked` job, applied in order.
  `WWHD_VK_PACK_REG_WRITES=0` as before.
- **The split checked live** (23:13): every 90 frames it ran, if the render thread waited out 70 % or more of the scene
  thread's draw time at the joins, the render thread draws the scene itself for 900 frames, then tries again (as the
  Quest's default, measured live). `WWHD_VK_SPLIT_LIVE_CHECK=0` as before. Log: "[vulkan scene thread] split off ...".

## Auto Mode steps in again (23:23 build)

The 23:18 log: the spikes at 86-89 fps (late frames 1-14 per 10 s, from 53-85), the game drawing 92-96 % of its
in-between frames at the 90 target. Auto stayed at 90: it left only under 90 % in 4 of 6 one-second slices, and the
SteamVR slow state's detector, on and off every 10-20 s, emptied its slices and added 3 s of settling each time. The
owner: Auto must step in whenever 90 is not held, so there is no jitter. Now it leaves under 98 % (kAutoDrop, its keep
share too), and the slow state pauses the judging without emptying it (a menu, a load or another camera still settle).
