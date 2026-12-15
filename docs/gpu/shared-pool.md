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

## A/B results on `main` (SM-G998B, 2026-12-15)

Upstream `metal2vulkan` and `reims-vgpu` already include unbound-access gating for declared heaps
(`A-declared-heap-that-no-command-reaches-by-address-i.patch`), `copied_shared` gating on
`writes_unbound`, and the `DRM_FORMAT_MOD_LINEAR` (`explicit: true`) fallback for `Laid::DmaBuf`
textures. Together with this PR's AHB BLOB Shared pool host (`pool_host_memory = 2`) and opt-in
`Device::import_dma_buf_non_coherent`, measured on SM-G998B (Exynos 2100, Mali-G78 r38p0,
upstream APPS mode with `--gpu-not backboardd`, `--env REIMS_VGPU_LOG=warn,reims_vgpu::summary=debug`,
toggling `files/pool-ab` between `1` and `0` on the same APK):

- **Pool OFF (`files/pool-ab = 0`):** `rt copied: writable` totaled **509 commits, 42.6 MB,
  22.3 ms** of CPU compare-and-copy across active 10 s windows during boot + Home drags (peaking
  at 342 commits / 14.1 MB and 133 commits / 22.0 MB / 12.9 ms).
- **Pool ON (`files/pool-ab = 1`):** `gpu-host: pool: AHB dma-bufs (1024 MiB at 0x10000000000)`;
  across 674 submits, `rt copied: writable` dropped to **0 commits, 0 B, 0.000 ms**,
  `over-copies` **0 B**, `textures_copied_over` **0** (up to 71 active textures), and the Home
  Screen rendered cleanly with zero visual artifacts.
