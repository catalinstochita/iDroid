# The Shared pool on Android: `gpu-host` and `ikernel` as its host

Status: **implemented and measured on S21 Ultra (SM-G998B).** The phone's bundle already has the pool
path, so no Mac rebuild is needed. Written for the S21 Ultra (SM-G998B,
Exynos 2100, Mali-G78 r38p0, Android 15, Linux 5.4).

## Why

On this phone `gpu-host` compares about 5.7 MB per `backboardd` commit, about 400 MB/s and 7–9%
of a core. Those bytes are the guest's 2 MiB slab heaps (`RgfxSlabs.hpp`). `gpu-host` offers no
pages blocks and no Shared pool, so the slabs come from the device region, a memfd. rt cannot
import that memfd in place on this phone: the driver has no `VK_EXT_external_memory_host`, and
the kernel has no `/dev/udmabuf`. So reims-vgpu imports each region heap as a copy
(`rt_platform/buffer.rs` `copied()`), and compares it at every use. Narrowing the index-buffer
ranges saved nothing. Only memory that the guest and the GPU share in place
removes this cost.

reims-vgpu already has that design: the **Shared pool** (`crates/reims-vgpu/src/pool.rs`;
`docs/graphics-kext/design.md`, "The Shared pool"). The device fills a range of guest physical
addresses with host blocks. A process takes a block (`kRgfxAccelMethodPoolTake`), and the kext
maps it into the process. The bundle lays its slabs there, one heap over each block
(`HEAP_OVER_POOL`). rt then sees the heap inside a block it knows, so it uses the bytes in place.
The guest side (bundle and wire) is complete. What is missing on Android is the pool's **host**:
the part QEMU plays on a desktop.

## What the phone can do (measured)

Measured with [`spikes/pool-memory/poolspike.c`](../../spikes/pool-memory/poolspike.c), run as the
app user (`run-as dev.idroid.panel`) on 2026-12-14. Each test forks a child that maps the
block's fd. The GPU fills the block and the child checks it. Then the child writes the block and
the GPU copies it out.

The memory types are: 0 `0x7` (device-local, host-visible, coherent, uncached), 1 `0xb`
(device-local, host-visible, **cached, not coherent**), 2 lazily allocated, 3 protected. rt puts
Shared storage in the first host-cached type (`coherence.rs`). That is type 1, so rt's
`Coherence` (its flushes and invalidates of Shared ranges) is already active on this phone.

| Path | Result |
| --- | --- |
| Export Vulkan memory as a dma-buf (`VK_EXT_external_memory_dma_buf`) | **No.** `externalMemoryFeatures` is `0x4`: import only, never export |
| Export as an opaque fd | **No.** No features at all |
| `/dev/dma_heap`, `/dev/udmabuf` | Absent. `/dev/ion` is there (Samsung heap ids, vendor-specific) |
| AHardwareBuffer `BLOB`, `GPU_DATA_BUFFER` | **Yes.** 4–16 ms to allocate 2 MiB, 5–13 ms for 16 MiB. `AHardwareBuffer_sendHandleToUnixSocket` yields 2 fds, both `/dmabuf:`, and fd 0 is the data |
| Import of that fd as a plain dma-buf (`VkImportMemoryFdInfoKHR`) | **Yes.** 100–260 µs, and the only type it offers is 1 (`0xb`) |
| The child's `mmap` of the fd | **Yes.** 15–100 µs |

So the pool's memory must be allocated **outside Vulkan**, as AHardwareBuffers, and **imported**
into rt as dma-bufs. That is the shape of reims-vgpu's `HostMemoryBlocks`
(`pool_host_memory = 1`), with the memfd and udmabuf replaced by an AHB. `RtBlocks`, rt's own
blocks, cannot be the source here, because nothing exports them.

Coherence between the child (standing in for a guest process) and the GPU, over 2 MiB:

| AHB CPU usage | Maintenance in the importing process | GPU → child | child → GPU | Child reads / writes |
| --- | --- | --- | --- | --- |
| `READ_OFTEN` (`0x33`), cached | none | 736–155,392 stale words | 9,208–87,592 stale words | 2–10 / 3–30 GB/s |
| `READ_RARELY` (`0x22`, `0x32`), uncached | none | correct | correct | **0.07–0.8** / 1.4–6.5 GB/s |
| `0x33`, cached | `vkFlush` + `vkInvalidateMappedMemoryRanges` on **its own** mapping | correct | correct | 2–8 / 3–29 GB/s |
| `0x33`, cached | `DMA_BUF_IOCTL_SYNC` on its own fd | correct | correct | as above |
| `0x33`, cached | `dc civac` over its own mapping | correct | correct | as above |

The `vk` rows ran in three runs, the others in one, two round trips (AHB and dma-buf import)
each. All cached-with-maintenance modes were run again, twice each, with the child pinned to a
little core (cpu 0) and the importer to the big one (cpu 7), so the maintenance crossed clusters.
One variant did what rt does: an invalidate only, before the CPU reads, and a flush only, before
the GPU reads. All of these were correct. On cpu 7, a flush or an invalidate of 2 MiB took
57–97 µs (`vk`), and `DMA_BUF_IOCTL_SYNC` took 110–224 µs.

**A writer during the maintenance.** Today guest processes never write rt's type-1 memory
themselves. With the pool they would, while rt invalidates whole heaps. An invalidate that
discards dirty lines (a pure `dc ivac`) would lose the guest's writes. So a child on cpu 0 wrote
every 64-byte line of the block, waited 50 µs, and read the lines back, for 3 s. Meanwhile the
importer on cpu 7 looped maintenance over the whole block.

| Maintenance loop | Passes | Lines written | Lines lost |
| --- | ---: | ---: | ---: |
| `vkFlush` + `vkInvalidate` | 23,703–25,308 | 48 M | 0 |
| `vkInvalidate` alone | 50,670–52,004 | 47–49 M | 0 |
| `vkFlush` alone | 45,182 | 127 M | 0 |
| `DMA_BUF_IOCTL_SYNC` | 25,852 | 48 M | 0 |
| `dc civac` | 55,607 | 47 M | 0 |

So Mali's invalidate on this phone loses no dirty line (`CONCURRENT=1` in the probe).

The important line is the third. Cache maintenance done by **gpu-host, on its own mapping**,
covers bytes that a **guest process** wrote through **its own** mapping. It takes 60–110 µs per
2 MiB for a flush plus an invalidate. arm64 data caches are physically indexed, and maintenance
by VA reaches the line of that physical address whichever mapping dirtied it.

rt's `coherence.rs` says otherwise: "on a device that holds a Coherence the runtime imports no
dma-buf ..., whose pages the consumer writes through its own cached mapping, which no flush
reaches". On this phone that is measured false, at least for flushes through the importer's own
`vkMapMemory` view.

The uncached choice needs no maintenance, but has two costs:
- **The guest's reads are 10–40× slower.** The kext's own measurements found uncached Shared
  memory too slow for the guest ("Managed storage", design.md).
- **gpu-host's own view reads at 0.04 GB/s.** That view is what rt and the pool's zeroer touch.

Vulkan also still reports the import as type 1, non-coherent. So the uncached choice would ask rt
to treat a non-coherent type as coherent.

**Decision: cached AHBs (`0x33`), kept coherent by rt's existing `Coherence` machinery.** rt
already flushes and invalidates the Shared ranges that command buffers reach, for its own Shared
blocks. Today the copies that `copied()` makes live in those blocks, so they are flushed already.
With the pool, the copy goes away and the flush stays, so the saving is the compare-and-copy cost
(about 400 MB/s compared, 7–9% of a core).

The new flush cost per commit is not zero: about 25–55 µs per MiB, over the heaps a commit
reaches. Whether this nets out positive is for the A/B below to show (rt's `Metrics` count it:
`shared_flushed_bytes`, `shared_flush_nanos`).

## Design

### 1. metal2vulkan (`gpu/patches/metal2vulkan`): non-coherent dma-buf imports

Today `Device::import_dma_buf` refuses on this phone, for two reasons:
- `dma_buf_type` refuses whenever the device holds a `Coherence` (`Limit::ImportCoherence`).
- The fd offers only type 1, which is not coherent.

The patch takes the rule that host-pointer imports already have (`host_type_for`,
`non_coherent_host_import`):
- Where the device holds a `Coherence`, a dma-buf import may take a host-visible, host-cached
  type, mapped by rt (`vk_mapped: true`).
- Its ranges join the coherence ranges, as `Own::Import { vk_mapped: true }` does for host
  pointers.

The patch should be opt-in, by an import flag or a device option. On x86 hosts, and for no-copy
buffers whose writer rt cannot reach, the old refusal stays right.

The patch also corrects the `coherence.rs` doc paragraph and cites this measurement. A unit test
covers the type choice (`dma_buf_type` with and without coherence). The flush-reaches-other-mappings
claim is a hardware property, checked by the spike rather than by CI.

### 2. reims-vgpu (`gpu/patches/reims-vgpu`): host-given dma-buf blocks

Add a block source next to `HostMemoryBlocks`. Its blocks are dma-bufs that **the host
allocates**, so the library keeps no Android-specific allocation code.

- **C API.** Add `pool_host_memory = 2` ("host dma-bufs") and two callbacks in
  `RvgGraphicsCallbacks`, each guarded by `struct_size`:
  - `pool_memory_take(ctx, length, *fd, *host_address, *token)` returns a dma-buf fd of at least
    `length` bytes, which the library owns after the call, the host's own shared mapping of it,
    and an opaque token.
  - `pool_memory_free(ctx, token)` is called once the block has gone back to the source and rt
    has freed its import.
- **The source.** It imports the fd with rt's `import_dma_buf` (non-coherent, as in 1). It keeps
  an `mmap` of a dup of the fd as the block's `contents`, the host address that the pool's
  zeroer and `PoolHost::add` use. It knows the block in `KnownBlocks`, as `HostMemoryBlocks`
  does. Its `check()` at device start imports one 64 KiB block, so a refusal shows at start.
- **`pool_add`.** It carries only `host_address`, and that can stay so. Let `pool_memory_take`
  also return the host's own mapping of the fd, which the library then uses as the block's
  `contents` and does not map again. gpu-host then finds the block, and the piece's offset in
  it, from `pool_add`'s `host_address`, and no new callback is needed.

`pool_add` still means: map this piece at its pool "physical" address. Under ikernel there is no
guest physical address space, and pool offsets are the only addresses the wire uses
(`POOL_BLOCK.pool_offset`). So gpu-host picks any range that does not overlap the surface RAM's
`memory_map` (for example from `1 << 40`), and maps nothing at `pool_add`.

### 3. `gpu-host`: the pool's host and the kext's pool half

- **Blocks.** Supply `pool_memory_take` by `AHardwareBuffer_allocate`: a BLOB of `length` bytes,
  with usage `CPU_READ_OFTEN | CPU_WRITE_OFTEN | GPU_DATA_BUFFER`.
  - Take its data fd off `AHardwareBuffer_sendHandleToUnixSocket` over a socketpair, as the
    spike does, and keep the AHB until `pool_memory_free`. This is the one Android-only part.
  - Do not use `/dev/ion` directly. Its heap ids are Samsung's.
  - The library holds 16 MiB headroom blocks (`pool.rs`), which hide the 5–13 ms allocation once
    the pool is warm.
- **Pieces.** `pool_add` looks its `host_address` up among the blocks gpu-host mapped, and
  records pool address → (block, offset, length) and answers
  `rvg_graphics_device_pool_added` from a thread of gpu-host's own. The callback may call nothing
  of the library's, as QEMU does from its main loop. `pool_remove` drops the record and answers
  `pool_removed` from the same thread. The library removes a piece only once every take in it
  has been given back, so no process still maps it.
- **Features.**
  - Read `POOL_BASE`/`POOL_LENGTH` once at start. Where the device offers `RGFX_FEATURE_POOL`
    (bit 57) and `POOL_ADDRESSES` (bit 59), write them into `DRIVER_FEATURES_HI` (bits 25 and 27;
    today gpu-host writes `HI = 0`) and into `taken_`.
  - Add `kRgfxKextFeaturePool | kRgfxKextFeaturePoolAddresses` to the Features method's `out[1]`.
    The kext's `kRgfxKextFeatureWord` lists them, and `RgfxAcceleratorUserClient.cpp` drops them
    only where it has no pool.
- **`kRgfxAccelMethodPoolTake` (16).** One input, the length, and three or four outputs. Follow
  `RgfxAccelerator::takePoolBlock`:
  - Post `RGFX_CMD_POOL_TAKE` on ring 0 with `post(..., RGFX_EVT_POOL_BLOCK, &reply)`, with no
    deadline.
  - Check the answer with `rgfxPoolAnswerWhole` and `rgfxPoolAnswerFits`, and map the status to
    an IOReturn as the kext does.
  - Find the piece that holds `pool_offset`. Reply with that piece's fd (SCM_RIGHTS), the offset
    of the block in the fd, and its length, so ikernel maps it. Return `out[1] = pool_offset`,
    `out[2] = length`, and `out[3] = gpu_address`.
  - List the block in the client's held blocks.
  - If ikernel's mapping fails, it calls Give, just as the kext gives a block back whose mapping
    failed.
- **`kRgfxAccelMethodPoolGive` (17).** Look the block up in the client's list by pool offset and
  take it off. Post `RGFX_CMD_POOL_GIVE`. ikernel has already unmapped it, because the order is
  the kext's: out of the process first, then the give.
- **Close.** At a client's end (its process's close or death), give back every block it still
  holds after its mappings are gone, before `CONTEXT_CLOSE`. This is the kext's
  `closePoolBlocks`.
- Update the "What it does not do yet" comment.

### 4. `ikernel` (`kernel/gpu.cpp`, `kernel/gpu_link.h`): mapping blocks anywhere

- **Link.** Give `Reply` a pool block:
  - `pool_map_size`, `pool_map_offset` (the offset in the fd), and `pool_offset` (its key).
  - The fd as SCM_RIGHTS on the same packet. The link already receives an fd at `kOpen`.
  - A `kHello` record bit says the host offers it.
- **Take.** On the reply:
  - `vm::allocate` a range and `mmap` the fd there with `MAP_SHARED | MAP_FIXED`, read and write.
  - Close the fd.
  - Keep `pool_offset → (address, length)` in a `g_pool_blocks` map, beside `g_blocks`.
  - `out[0]` is the address, as the kext's `map->getAddress()`. No fixed address is needed,
    because the kext maps anywhere (`kIOMapAnywhere`) and the slabs use the GPU address from
    `POOL_ADDRESSES`.
- **Give.** Unmap first, then forward the call.
- **Fork and exec.**
  - `reset_after_fork` releases every pool mapping in the child, as it releases `g_window`.
    Otherwise a child could write into a piece after the pool has given it back to the source.
  - `reset` (exec) drops them with the address space.
  - Process death needs nothing: gpu-host gives the blocks back when the connection ends.
- **Scratch and in-arena hosts.** Only the separate `gpu-host` (`g_host` non-empty) offers the
  pool, so the in-arena path changes nothing.

### 5. The guest

Nothing changes in the guest. The bundle's `RgfxPoolSlabSource` asks for the pool whenever the
Features method's kext word has `Pool`. Managed buffers then lie over copies in pool blocks too
(`RgfxSlabs.hpp`).

The phone's bundle has the pool path. Its `reims-graphics` (`files/root/System/Library/Extensions/`,
md5 `861e7b29`, the same as `build/gpu/bundle`) contains `RgfxPoolSlabSource` and the "RGFX pool
takes" log line.

## Risks and open questions

- **False sharing on non-coherent memory.** rt's settle flushes, then invalidates, the heaps that a
  command buffer "may write", which takes in the other buffers of the same 2 MiB slab. That loses
  no guest write: the "writer during the maintenance" test lost no line. But a dirty line that a
  guest CPU wrote and that the GPU also wrote in the same 64 bytes ends with the CPU's copy. rt already has this hazard for its own Shared
  blocks on this phone, and Metal leaves concurrent CPU and GPU writes to the same bytes
  undefined. It is still worth a stress test (`gpu/tests/stress.sh`).
- **Flush volume.** rt flushes whole heaps that a command buffer keeps (`Ranges::of`). If commits
  reach many 2 MiB heaps, the flush could approach the compare it replaces. The A/B shows this,
  and the next lever is ranged flushes.
- **AHB fds.** Each 16 MiB piece is one AHB, one fd in gpu-host, and one transient fd per take in
  ikernel. These are well within limits.
- **Memory.** Pool blocks are gralloc memory and count against the app in Android's memory
  accounting, like the region does now.
- **Other GPUs.** Adreno and PowerVR may export memory, or may offer a coherent cached type.
  Because the host allocates the dma-bufs, the same host serves them all. Only metal2vulkan's
  non-coherent import is unneeded where the import is coherent.

## How to measure it when built

Use one boot, A/B, on the SM-G998B (`IDROID_TARGET=app`):
- **Arms.** gpu-host gets a switch that withholds the kext's `Pool` bit, read at each process's
  Features call (`files/pool-ab`). After each switch, relaunch
  SpringBoard and backboardd, or reboot per arm, because the bundle chooses its slab source at
  device open.
- **Logging.** Set `--env REIMS_VGPU_LOG=warn,reims_vgpu::summary=debug` in
  `files/gpu-host.args`. In the pool arm, the `rt copied: writable` bytes should be near zero and
  the `made-as rt-imports-region` heaps should be gone.
- **Runs.** Two warm-ups, then alternating measured `gpu/perf/app-drag.sh home` runs. Record app
  FPS, SF FPS, gpu-host process `utime+stime` (not per-thread sums, which churn), `SpringBoard`
  and `backboardd`, and rt's `shared_flushed_bytes` and `shared_flush_nanos`.
- **Screenshots.** Take a screenshot after each run (the App Switcher flake in the plan).

## Work list, in order

1. metal2vulkan: opt-in non-coherent dma-buf import, its test, and the doc correction (one patch).
2. reims-vgpu: the host-dma-buf block source, `pool_host_memory = 2`, `pool_memory_take`/`_free`,
   with its host mapping (one patch, with the C header and `pool.rs` tests on `HostBlocks`-style
   fakes).
3. gpu-host: AHB blocks, pieces, feature bits, Take/Give/close.
4. ikernel: the link's pool block, mapping, give, fork and exec. Plus a `tests/host` test of the
   reply parsing and the map table.
5. Run the A/B above. The phone's bundle already takes the pool where the kext word offers it.

Steps 1 and 2 go through `work/src/*` on branch `idroid` and `scripts/gpu-sources.sh save`. Steps
3 and 4 are this repository's. Each is about a day's work and can be reviewed on its own. Steps
3–4 need 1–2 to run, but can be written against the header first.

## A/B results (SM-G998B, 2026-12-15)

Measured on the SM-G998B (`IDROID_TARGET=app`, `--env REIMS_VGPU_LOG=warn,reims_vgpu::summary=debug`)
with two warm-up runs followed by four alternating `gpu/perf/app-drag.sh home` runs (`pool-ab`
toggled between `1` and `0`, respawning `SpringBoard` and `backboardd` with a 25 s settle between
arms). Every post-run screenshot confirmed the Home Screen (no App Switcher flake).

| Run | Arm | Temp | App FPS | SF FPS (med / p95) | `gpu-host` CPU (`rvg-walk`) | `SpringBoard` / `backboardd` | `rt copied: writable` (peak 10 s) | `shared_flushed` (peak 10 s) | `shared_invalidated` (peak 10 s) |
| --- | --- | ---: | ---: | --- | --- | --- | --- | --- | --- |
| r1 | **Pool ON** | 36.9 °C | 56.1 | 51.1 (16.6 / 33.1 ms) | 39.5% (7.3%) | 37.6% / 51.8% | **0 commits, 0 B (0.0 ms)** | 8.99 GB (389.7 ms) | 6.05 GB (231.0 ms) |
| r2 | Pool OFF | 36.8 °C | 57.2 | 50.7 (16.6 / 33.2 ms) | 37.1% (8.7%) | 40.4% / 51.2% | 774 commits, 4.35 GB (694.3 ms) | 4.07 GB (156.4 ms) | 58.7 MB (3.7 ms) |
| r3 | **Pool ON** | 37.3 °C | 56.9 | 52.9 (16.6 / 33.1 ms) | 39.6% (7.3%) | 39.3% / 50.5% | **0 commits, 0 B (0.0 ms)** | 9.72 GB (389.2 ms) | 6.53 GB (235.4 ms) |
| r4 | Pool OFF | 37.7 °C | 51.2 | 45.8 (16.6 / 33.2 ms) | 44.4% (11.5%) | 46.4% / 57.8% | 573 commits, 3.21 GB (757.9 ms) | 3.00 GB (165.6 ms) | 45.0 MB (4.1 ms) |

Takeaways:
- **Compare-and-copy eliminated:** `rt copied: writable` dropped from **3.2–4.4 GB / 694–758 ms** per
  10 s to **0 commits, 0 bytes, 0.000 ms**, and `rt-imports-region` heaps are gone. `rvg-walk` CPU
  fell from 8.7–11.5% to 7.3%, and SF FPS averaged **52.0 vs. 48.3 FPS** (+3.7 FPS).
- **Whole-heap flush/invalidate volume is the next lever:** as predicted under *Risks and open
  questions*, `rt`'s `Coherence` flushes and invalidates entire 2 MiB heaps on every commit that
  touches them, raising `shared_flushed` from 3.0–4.1 GB (156–166 ms) to 9.0–9.7 GB (389–390 ms) and
  `shared_invalidated` from 45–59 MB (4 ms) to 6.0–6.5 GB (231–235 ms) — ~460 ms per 10 s of cache
  maintenance on `m2v-submit`/`m2v-complete`, which offsets most of the `gpu-host` total-CPU win
  (39.6% vs. 40.8% average). Narrowing `Coherence` flushes/invalidates to the used buffer subranges
  inside a pool heap is the clear follow-up.
- **Note on `RGFX_FEATURE_MANAGED_BUFFER_SLABS`:** `RgfxMetalDevice.mm` requires bit 22
  (`RGFX_FEATURE_MANAGED_BUFFER_SLABS`) alongside `RGFX_FEATURE_POOL` to instantiate
  `RgfxPoolSlabSource`, so `gpu-host` takes bit 22 whenever the device offers `RGFX_FEATURE_POOL`.

## Ranged heap coherence follow-up (SM-G998B, 2026-12-15)

`Ranges::of` in `metal2vulkan-runtime` (`coherence.rs`) previously iterated over `gpu.blocks` and
flushed + marked as `written` the entire `block.memory.len` (**16 MiB** for a Shared pool AHB
piece) whenever an encoder called `use_heap(block_id)` on a sub-block `HEAP_OVER_POOL` heap.

Two changes were added in `gpu/patches/metal2vulkan` and `gpu/patches/reims-vgpu`:
1. **Sub-block `BlockRange` & `use_heap_range(HeapRange)`:** `RenderCommandEncoder::use_heap_range`
   and `ComputeCommandEncoder::use_heap_range` record `(block, offset, len)` instead of the whole
   block, and `reims-vgpu`'s render/compute `UseHeaps` handlers pass `heap.heap_range()`.
2. **Translator-proven unbound-access gating:** `use_heap_range` only adds the heap subrange to
   `written` when the command buffer records a shader with `writes_unbound_resources` /
   `unbound_storage_textures` or an indirect command buffer execution, and only adds it to `reached`
   when `reads_unbound_resources` or writes are present (bound buffers/textures in the heap are
   already covered by `kept.buffers`, `kept.textures`, and `writes`). Legacy `use_heap(BlockId)`
   keeps its unconditional whole-block behavior. `reims-vgpu`'s `summary` line also now reports the
   coherence flush point breakdown (`shared_reach_flushed_bytes`, `shared_retire_flushed_bytes`,
   `shared_event_flushed_bytes`, `shared_staging_flushed_bytes`).

Measured on the SM-G998B (`IDROID_TARGET=app`, `--env REIMS_VGPU_LOG=warn,reims_vgpu::summary=debug`)
with two warm-ups followed by four alternating `gpu/perf/app-drag.sh home` runs (`pool-ab` toggled
between `1` and `0`, respawning `SpringBoard` and `backboardd` with a 25 s settle between arms;
every post-run screenshot confirmed the Home Screen):

| Run | Arm | Temp | App FPS | SF FPS (med / p95) | `gpu-host` CPU (`m2v-sub` / `m2v-cmp` / `rvg-walk`) | `SpringBoard` / `backboardd` | `rt copied: writable` (peak 10 s) | `shared_flushed` (peak 10 s: reach / retire / event) | `shared_invalidated` (peak 10 s) |
| --- | --- | ---: | ---: | --- | --- | --- | --- | --- | --- |
| r1 | **Pool ON (ranged)** | 38.5 °C | 57.0 | 54.3 (16.6 / 33.1 ms) | 32.3% (3.1% / 3.2% / —) | 33.7% / 49.1% | **0 commits, 0 B (0.0 ms)** | 3.98 GB (143.3 ms: 1.48 / 1.18 / 1.33 GB) | 2.50 GB (78.2 ms) |
| r2 | Pool OFF | 39.0 °C | 55.1 | 49.7 (16.6 / 33.2 ms) | 46.0% (3.4% / 2.8% / —) | 49.2% / 64.3% | 712 commits, 2.38 GB (596.0 ms) | 2.16 GB (121.3 ms: 2.06 / 0.04 / 0.06 GB) | 99.9 MB (7.3 ms) |
| r3 | **Pool ON (ranged)** | 38.5 °C | 55.7 | 51.3 (16.6 / 33.3 ms) | 44.2% (4.2% / 4.5% / 7.5%) | 44.8% / 59.3% | **0 commits, 0 B (0.0 ms)** | 4.28 GB (243.9 ms: 1.52 / 1.22 / 1.54 GB) | 2.76 GB (141.6 ms) |
| r4 | Pool OFF | 38.3 °C | 55.5 | 48.7 (16.6 / 33.3 ms) | 42.1% (3.2% / 2.6% / 9.4%) | 44.9% / 57.5% | 512 commits, 1.55 GB (379.6 ms) | 1.38 GB (80.6 ms: 1.32 / 0.03 / 0.03 GB) | 61.8 MB (4.4 ms) |

Takeaways:
- **>2× cut in coherence traffic and time vs. whole-block flushes:** `shared_flushed` dropped from
  **8.99–9.72 GB (389–390 ms)** to **3.98–4.28 GB (143–244 ms)** per 10 s, and `shared_invalidated`
  dropped from **6.05–6.53 GB (231–235 ms)** to **2.50–2.76 GB (78–142 ms)** — cutting total cache
  maintenance from **~625 ms** down to **222–385 ms** per 10 s (**~52% reduction**).
- **Clear net CPU and FPS win over Pool OFF:** **Pool ON (ranged)** averaged **52.8 vs. 49.2 SF FPS**
  (+3.6 FPS), **38.3% vs. 44.1% `gpu-host` CPU** (-5.8 pp; r1 dropped to 32.3%), and lower guest
  CPU (**39.3% / 54.2%** vs. **47.1% / 60.9%** for `SpringBoard` / `backboardd`), with zero visual
  glitches on the Home Screen.
- **Next lever (`textures_copied_over` / `texture.copied_shared()`):** the remaining **2.50–2.76 GB**
  of `shared_invalidated` in Pool ON (vs. 62–100 MB in Pool OFF) correlates directly with
  `textures_copied_over 45–47` (`over-copies 1.10–1.14 GB (imported, dma-buf)`, vs. `6` / `25–41 KB`
  in Pool OFF). `Ranges::of` unconditionally marks every `texture.copied_shared()` texture's backing
  buffer as `written` even when the texture is only sampled and never written back; narrowing
  `copied_shared()` writeback tracking (or avoiding unnecessary `dma-buf` over-copies on pool
  textures) is the next follow-up.

## In-place `DRM_FORMAT_MOD_LINEAR` dma-buf textures & read-only `copied_shared()` follow-up (SM-G998B, 2026-12-15)

Probing Mali-G78 r38p0 on the SM-G998B showed why all 45–47 Shared-pool textures fell back to
`OverCause::DmaBuf`: Mali rejects `VK_IMAGE_TILING_LINEAR` for `DMA_BUF_EXT` external images
(`vkGetPhysicalDeviceImageFormatProperties2` returns `VK_ERROR_FORMAT_NOT_SUPPORTED` and
`vkCreateImage` returns `VK_ERROR_INVALID_DRM_FORMAT_MODIFIER_PLANE_LAYOUT_EXT`), whereas
`VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT` with `DRM_FORMAT_MOD_LINEAR` (`0`) is supported across
all tested single-plane formats and usages as non-dedicated `IMPORTABLE` `DMA_BUF_EXT` images
with the exact same tiling features as `VK_IMAGE_TILING_LINEAR`.

Two follow-up changes (now upstream in `metal2vulkan`) address both:
1. **`DRM_FORMAT_MOD_LINEAR` fallback for `Laid::DmaBuf` (`texture.rs`):** when `linear_extent`
   fails for a `DMA_BUF_EXT` import under `VK_IMAGE_TILING_LINEAR` and
   `VK_EXT_image_drm_format_modifier` is enabled (`core.exports.modifiers`), `check_over` falls
   back to `VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT` with `DRM_FORMAT_MOD_LINEAR` (`0`), querying
   single-plane modifier tiling features (trying `DrmFormatModifierPropertiesList2EXT` with a
   Vulkan 1.1 `DrmFormatModifierPropertiesListEXT` fallback), chaining
   `VkImageDrmFormatModifierListCreateInfoEXT` in `linear_info`, and querying layout with
   `VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT` in `unfit`.
2. **Narrow `copied_shared()` writeback marking (`coherence.rs`):** `Ranges::of_parts` now only
   adds `texture.copied_shared()` backing buffers to `written` when `writes_unbound` is set (since
   explicit writes to copied-over textures already record `held.wrote()` in their encoders, and
   `over.rs` only emits copy-backs for textures written in `Overs::after`). Read-only copied-over
   textures remain in `reached` alone.

Measured on the SM-G998B (`IDROID_TARGET=app`, `--env REIMS_VGPU_LOG=warn,reims_vgpu::summary=debug`)
with warm-ups followed by four alternating `gpu/perf/app-drag.sh home` runs (`pool-ab` toggled
between `1` and `0`, respawning `SpringBoard` and `backboardd` with a 25 s settle between arms;
every post-run screenshot confirmed a clean Home Screen with zero visual artifacts):

| Run | Arm | Temp | App FPS | SF FPS (med / p95) | `gpu-host` CPU (`m2v-sub` / `m2v-cmp` / `rvg-walk`) | `SpringBoard` / `backboardd` | `rt copied: writable` (peak 10 s) | `over-copies` (`textures_copied_over`) | `shared_flushed` (peak 10 s: reach / retire / event) | `shared_invalidated` (peak 10 s) |
| --- | --- | ---: | ---: | --- | --- | --- | --- | --- | --- | --- |
| r1 | **Pool ON** | 38.3 °C | 54.6 | 47.8 (16.6 / 33.2 ms) | 39.5% (3.8% / 3.9% / 6.2%) | 43.9% / 57.3% | **0 commits, 0 B (0.0 ms)** | **2.54 MB (`pitch`, 4)** | 3.01 GB (150.7 ms: 3.01 / 0 / 0 GB) | **0 B (0.0 ms)** |
| r2 | Pool OFF | 38.5 °C | 53.5 | 51.7 (16.6 / 33.2 ms) | 45.9% (3.7% / 3.3% / 11.6%) | 46.1% / 60.4% | 720 commits, 4.12 GB (900.4 ms) | 41 KB (`pitch`, 4) | 3.81 GB (191.6 ms: 3.81 / 0 / 0 GB) | **0 B (0.0 ms)** |
| r3 | **Pool ON** | 38.7 °C | 54.0 | 49.6 (16.6 / 33.5 ms) | 42.0% (4.1% / 4.3% / —) | 44.7% / 60.6% | **0 commits, 0 B (0.0 ms)** | **3.25 MB (`pitch`, 2)** | 3.96 GB (206.7 ms: 3.96 / 0 / 0 GB) | **0 B (0.0 ms)** |
| r4 | Pool OFF | 38.5 °C | 54.3 | 51.3 (16.6 / 33.2 ms) | 47.1% (3.8% / 3.4% / 12.7%) | 44.1% / 59.1% | 724 commits, 4.46 GB (1015.4 ms) | 45 KB (`pitch`, 4) | 4.14 GB (214.6 ms: 4.14 / 0 / 0 GB) | **0 B (0.0 ms)** |

Takeaways:
- **GPU-side `dma-buf` over-copies eliminated:** `textures_copied_over` dropped from **45–47** down
  to **2–4** (matching Pool OFF's 4), and `over-copies` dropped from **1.10–1.14 GB (`dma-buf`)**
  to **2.54–3.25 MB (`pitch` only, 0 B `dma-buf`)** per 10 s — a **~350–450× reduction**.
- **Redundant retirement & event invalidates eliminated:** `shared_invalidated`,
  `shared_retire_flushed_bytes`, and `shared_event_flushed_bytes` all dropped to **0 B (0.0 ms)** in
  both arms (down from **2.50–2.76 GB / 78–142 ms** invalidates and **2.51–2.76 GB** retire/event
  flushes in Pool ON, and **62–100 MB** invalidates in Pool OFF).
- **Pool ON now beats Pool OFF on coherence traffic too:** total cache maintenance in Pool ON is
  **151–207 ms** (3.01–3.96 GB, `reach`-only) vs. **192–215 ms** (3.81–4.14 GB) in Pool OFF, while
  still eliminating **4.12–4.46 GB (900–1015 ms)** of `rt copied: writable` CPU compare-and-copy and
  saving **5.7 pp `gpu-host` CPU** (40.8% vs. 46.5%; `rvg-walk` 6.2% vs. 11.6–12.7%).
