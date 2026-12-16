// SPDX-License-Identifier: GPL-3.0-or-later
// Pool memory probe: can memory the GPU uses on this phone also be mapped, in place, by another
// process (an ikernel guest), as the Shared pool needs? docs/gpu/shared-pool.md has the results.
//
//   A. exportable HOST_VISIBLE Vulkan memory as a dma-buf, then as an opaque fd;
//   B. an AHardwareBuffer BLOB imported into Vulkan, as the AHB and as a plain dma-buf of its fd;
//   C. for each import that works, a round trip with a forked child that maps the fd: the GPU fills
//      the buffer and the child checks it, then the child writes it and the GPU copies it out.
//
// Usage (as the app user, e.g. under run-as dev.idroid.panel):
//   poolspike [AHB CPU usage, default 0x33 = READ_OFTEN|WRITE_OFTEN; 0x32 = READ_RARELY|WRITE_OFTEN]
//   MAINT=vk|sync|dc  this process does cache maintenance on its own view between the steps
//                     (vkFlush+vkInvalidateMappedMemoryRanges, DMA_BUF_IOCTL_SYNC, or dc civac)
//   MIB=N             blocks of N MiB instead of 2
// Build: aarch64-linux-android35-clang -O2 -o poolspike poolspike.c -lvulkan -landroid -lnativewindow
#define _GNU_SOURCE 1
#define VK_USE_PLATFORM_ANDROID_KHR 1
#include <android/hardware_buffer.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
double now(void);
static unsigned LEN = 2u << 20;
// Maintenance by this (the "host") process on behalf of the child, through its own view (MAINT).
#include <sched.h>
static VkDevice dev; static VkDeviceMemory g_mem;
static void pin(int cpu) { cpu_set_t c; CPU_ZERO(&c); CPU_SET(cpu, &c); int r = sched_setaffinity(0, sizeof c, &c); printf("  pid %d pinned to cpu %d: %s, on cpu %d\n", getpid(), cpu, r ? strerror(errno) : "ok", sched_getcpu()); }
static void maint(void* host, int fd, const char* when) {
  const char* m = getenv("MAINT");
  if (!strcmp(when, "after child writes") && getenv("MAINT2")) m = getenv("MAINT2");
  if (!m) return;
  double t0 = now();
  if (!strcmp(m, "sync")) {
    struct dma_buf_sync s = {DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW}; int a = ioctl(fd, DMA_BUF_IOCTL_SYNC, &s);
    s.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW; int b = ioctl(fd, DMA_BUF_IOCTL_SYNC, &s);
    if (a || b) printf("  sync ioctl failed %s\n", strerror(errno));
  } else if (!strcmp(m, "vkflush") || !strcmp(m, "vkinv")) {
    VkMappedMemoryRange r = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, 0, g_mem, 0, VK_WHOLE_SIZE};
    VkResult a = m[2] == 'f' ? vkFlushMappedMemoryRanges(dev, 1, &r) : vkInvalidateMappedMemoryRanges(dev, 1, &r);
    if (a) printf("  vk %s %d\n", m, a);
  } else if (!strcmp(m, "vk")) {
    VkMappedMemoryRange r = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, 0, g_mem, 0, VK_WHOLE_SIZE};
    VkResult a = vkFlushMappedMemoryRanges(dev, 1, &r), b = vkInvalidateMappedMemoryRanges(dev, 1, &r);
    if (a || b) printf("  vk flush %d invalidate %d\n", a, b);
  } else if (host) {
    for (char* p = host; p < (char*)host + LEN; p += 64) __asm__ volatile("dc civac, %0" ::"r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
  }
  if (strcmp(when, "concurrent")) printf("  maint %s (%s) %.0f us\n", m, when, (now() - t0) * 1e6);
}


#define CK(x) do { VkResult r_ = (x); if (r_) { printf("FAIL %s = %d\n", #x, r_); return 1; } } while (0)

static VkInstance inst; static VkPhysicalDevice pd; static VkQueue q; static uint32_t qf;
static VkPhysicalDeviceMemoryProperties mp;
static PFN_vkGetMemoryFdKHR getFd; static PFN_vkGetMemoryFdPropertiesKHR getFdProps;
static PFN_vkGetAndroidHardwareBufferPropertiesANDROID ahbProps;

double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

static void types(const char* what, uint32_t bits) {
  printf("  %s memoryTypeBits 0x%x:", what, bits);
  for (uint32_t i = 0; i < mp.memoryTypeCount; i++) if (bits & (1u << i)) printf(" [%u flags 0x%x]", i, mp.memoryTypes[i].propertyFlags);
  printf("\n");
}
static int pick(uint32_t bits, VkMemoryPropertyFlags want) {
  for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
    if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
  return -1;
}

static VkBuffer mkbuf(VkExternalMemoryHandleTypeFlags ext) {
  VkExternalMemoryBufferCreateInfo e = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, 0, ext};
  VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, ext ? &e : 0, 0, LEN,
    VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
    VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, VK_SHARING_MODE_EXCLUSIVE};
  VkBuffer b; if (vkCreateBuffer(dev, &bi, 0, &b)) return 0; return b;
}

static void submit_copy_fill(VkBuffer src, VkBuffer dst, int fill_dst, uint32_t val) {
  VkCommandPool pool; VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, 0, 0, qf};
  vkCreateCommandPool(dev, &pci, 0, &pool);
  VkCommandBuffer cb; VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, 0, pool, 0, 1};
  vkAllocateCommandBuffers(dev, &ai, &cb);
  VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, 0, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
  vkBeginCommandBuffer(cb, &bi);
  VkMemoryBarrier hb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, 0, VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
  vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &hb, 0, 0, 0, 0);
  if (fill_dst) vkCmdFillBuffer(cb, dst, 0, LEN, val);
  else { VkBufferCopy c = {0, 0, LEN}; vkCmdCopyBuffer(cb, src, dst, 1, &c); }
  VkMemoryBarrier b2 = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
  vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &b2, 0, 0, 0, 0);
  vkEndCommandBuffer(cb);
  VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, 0, 0, 0, 0, 1, &cb};
  vkQueueSubmit(q, 1, &si, 0); vkQueueWaitIdle(q);
  vkDestroyCommandPool(dev, pool, 0);
}

// Child: map fd, check it reads `expect`, then write `put` everywhere, report time.
static int child_check(int fd, uint32_t expect, uint32_t put) {
  int sv[2]; socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
  pid_t p = fork();
  if (p == 0) {
    if (getenv("PIN")) pin(0);
    double t0 = now();
    uint32_t* m = mmap(0, LEN, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    double t1 = now();
    if (m == MAP_FAILED) { printf("  child: mmap fd failed: %s\n", strerror(errno)); _exit(2); }
    size_t bad = 0; for (size_t i = 0; i < LEN / 4; i++) bad += m[i] != expect;
    double t2 = now();
    for (size_t i = 0; i < LEN / 4; i++) m[i] = put;
    double t3 = now();
    printf("  child: mmap %.0f us, %zu/%u words differ from 0x%x (read %.2f GB/s), wrote 0x%x (%.2f GB/s)\n",
           (t1 - t0) * 1e6, bad, LEN / 4, expect, LEN / (t2 - t1) / 1e9, put, LEN / (t3 - t2) / 1e9);
    _exit(bad ? 3 : 0);
  }
  int st; waitpid(p, &st, 0); close(sv[0]); close(sv[1]);
  return WIFEXITED(st) ? WEXITSTATUS(st) : 99;
}

static int roundtrip(const char* name, VkDeviceMemory mem, VkBuffer buf, void* host, int fd) {
  printf(" %s round trip:\n", name); g_mem = mem;
  if (getenv("PIN")) pin(7);
  // 1. CPU (vkMapMemory view, if any) vs GPU fill -> child
  submit_copy_fill(0, buf, 1, 0xA5A5A5A5u);
  maint(host, fd, "after GPU fill");
  int r = child_check(fd, 0xA5A5A5A5u, 0x5A5A5A5Au);
  maint(host, fd, "after child writes");
  // 2. child wrote 0x5A..: GPU copies buf -> plain readback buffer
  VkBuffer rb = mkbuf(0); VkMemoryRequirements rq; vkGetBufferMemoryRequirements(dev, rb, &rq);
  int t = pick(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
  if (t < 0) t = pick(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, 0, rq.size, (uint32_t)t};
  VkDeviceMemory rm; CK(vkAllocateMemory(dev, &ai, 0, &rm)); vkBindBufferMemory(dev, rb, rm, 0);
  uint32_t* rp; vkMapMemory(dev, rm, 0, LEN, 0, (void**)&rp);
  submit_copy_fill(buf, rb, 0, 0);
  size_t bad = 0; for (size_t i = 0; i < LEN / 4; i++) bad += rp[i] != 0x5A5A5A5Au;
  printf("  GPU read of child's writes: %zu/%u words wrong\n", bad, LEN / 4);
  if (host) {
    size_t hb = 0; for (size_t i = 0; i < LEN / 4; i++) hb += ((uint32_t*)host)[i] != 0x5A5A5A5Au;
    printf("  host vkMapMemory view of child's writes: %zu words wrong\n", hb);
  }
  vkDestroyBuffer(dev, rb, 0); vkFreeMemory(dev, rm, 0);
  return r || bad;
}

static int test_export(VkExternalMemoryHandleTypeFlagBits ht, const char* name) {
  VkPhysicalDeviceExternalBufferInfo ebi = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO, 0, 0,
    VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, ht};
  VkExternalBufferProperties ep = {VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
  vkGetPhysicalDeviceExternalBufferProperties(pd, &ebi, &ep);
  printf("== export %s: features 0x%x exportFrom 0x%x compatible 0x%x\n", name,
    ep.externalMemoryProperties.externalMemoryFeatures, ep.externalMemoryProperties.exportFromImportedHandleTypes,
    ep.externalMemoryProperties.compatibleHandleTypes);
  if (!(ep.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT)) { printf("  not exportable\n"); return 1; }
  VkBuffer b = mkbuf(ht); if (!b) { printf("  buffer create failed\n"); return 1; }
  VkMemoryRequirements rq; vkGetBufferMemoryRequirements(dev, b, &rq); types("buffer", rq.memoryTypeBits);
  int t = pick(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
  if (t < 0) t = pick(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  printf("  type %d flags 0x%x\n", t, t >= 0 ? mp.memoryTypes[t].propertyFlags : 0);
  VkExportMemoryAllocateInfo ex = {VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, 0, ht};
  VkMemoryDedicatedAllocateInfo ded = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, 0, 0, b};
  (void)ded;
  VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &ex, rq.size, (uint32_t)t};
  VkDeviceMemory m; double t0 = now(); CK(vkAllocateMemory(dev, &ai, 0, &m));
  printf("  allocate %.0f us\n", (now() - t0) * 1e6);
  CK(vkBindBufferMemory(dev, b, m, 0));
  void* host = 0; CK(vkMapMemory(dev, m, 0, LEN, 0, &host));
  VkMemoryGetFdInfoKHR gi = {VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, 0, m, ht};
  int fd = -1; CK(getFd(dev, &gi, &fd));
  printf("  fd %d\n", fd);
  char path[64], link[256] = {0}; snprintf(path, sizeof path, "/proc/self/fd/%d", fd); readlink(path, link, 255); printf("  fd is %s\n", link);
  return roundtrip(name, m, b, host, fd);
}

// A guest-like writer that keeps writing while this process does maintenance over the whole block:
// does the maintenance ever lose a write the child made through its own mapping?
static int concurrent(void* host, int fd) {
  volatile uint64_t* shared = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  shared[0] = 0; shared[1] = 0; shared[2] = 0;
  pid_t p = fork();
  if (p == 0) {
    pin(0);
    volatile uint32_t* m = mmap(0, LEN, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) _exit(2);
    uint64_t lost = 0, rounds = 0;
    for (uint32_t k = 1; !shared[0]; k++, rounds++) {
      for (size_t i = 0; i < LEN / 4; i += 16) m[i] = k;
      double t = now(); while (now() - t < 50e-6) {}
      for (size_t i = 0; i < LEN / 4; i += 16) lost += m[i] != k;
    }
    shared[1] = lost; shared[2] = rounds; _exit(0);
  }
  pin(7);
  double t0 = now(); int n = 0;
  while (now() - t0 < 3.0) { maint(host, fd, "concurrent"); n++; }
  shared[0] = 1; int st; waitpid(p, &st, 0);
  printf("  CONCURRENT %s: %d maintenance passes, child %llu rounds, %llu lines lost (of %llu written)\n",
         getenv("MAINT") ? getenv("MAINT") : "none", n, (unsigned long long)shared[2], (unsigned long long)shared[1],
         (unsigned long long)shared[2] * (LEN / 64));
  return shared[1] != 0;
}

static uint64_t g_usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN;
static int test_ahb(void) {
  printf("== AHardwareBuffer BLOB\n");
  AHardwareBuffer_Desc d = {LEN, 1, 1, AHARDWAREBUFFER_FORMAT_BLOB,
    g_usage | AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER, 0, 0, 0};
  printf("  usage 0x%llx\n", (unsigned long long)g_usage);
  AHardwareBuffer* ahb = 0; double t0 = now();
  int e = AHardwareBuffer_allocate(&d, &ahb); if (e) { printf("  allocate %d\n", e); return 1; }
  printf("  allocate %.0f us\n", (now() - t0) * 1e6);
  // the fds: send the handle over a socketpair and take them off the wire
  int sv[2]; socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
  if ((e = AHardwareBuffer_sendHandleToUnixSocket(ahb, sv[0]))) { printf("  send %d\n", e); return 1; }
  char data[4096]; char ctl[CMSG_SPACE(sizeof(int) * 16)];
  struct iovec iov = {data, sizeof data}; struct msghdr mh = {0, 0, &iov, 1, ctl, sizeof ctl, 0};
  ssize_t n = recvmsg(sv[1], &mh, 0);
  int fds[16], nf = 0;
  for (struct cmsghdr* c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c))
    if (c->cmsg_type == SCM_RIGHTS) { nf = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int); memcpy(fds, CMSG_DATA(c), nf * sizeof(int)); }
  printf("  handle message %zd bytes, %d fds:", n, nf);
  for (int i = 0; i < nf; i++) { char p[64], l[256] = {0}; snprintf(p, 64, "/proc/self/fd/%d", fds[i]); readlink(p, l, 255); printf(" %s", l); }
  printf("\n");
  int data_fd = -1, data_idx = -1;
  for (int i = 0; i < nf; i++) {
    off_t sz = lseek(fds[i], 0, SEEK_END);
    if (sz >= 0 && (size_t)sz >= LEN) {
      lseek(fds[i], 0, SEEK_SET);
      void* p = mmap(0, LEN, PROT_READ | PROT_WRITE, MAP_SHARED, fds[i], 0);
      if (p != MAP_FAILED) {
        munmap(p, LEN);
        data_fd = fds[i];
        data_idx = i;
        break;
      }
    }
  }
  if (data_fd < 0) { printf("  no mappable fd of size >= %u\n", LEN); return 1; }
  printf("  picked fd[%d] (fd %d)\n", data_idx, data_fd);
  // Import into Vulkan
  VkAndroidHardwareBufferPropertiesANDROID pr = {VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID};
  CK(ahbProps(dev, ahb, &pr)); types("ahb", pr.memoryTypeBits);
  VkBuffer b = mkbuf(VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID);
  int t = getenv("TYPE") ? atoi(getenv("TYPE")) : pick(pr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT); if (t < 0) t = __builtin_ctz(pr.memoryTypeBits);
  printf("  type %d flags 0x%x\n", t, mp.memoryTypes[t].propertyFlags);
  VkImportAndroidHardwareBufferInfoANDROID ii = {VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID, 0, ahb};
  VkMemoryDedicatedAllocateInfo ded = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, &ii, 0, b};
  VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &ded, pr.allocationSize, (uint32_t)t};
  VkDeviceMemory m; CK(vkAllocateMemory(dev, &ai, 0, &m)); CK(vkBindBufferMemory(dev, b, m, 0));
  void* host = 0;
  if (mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) vkMapMemory(dev, m, 0, LEN, 0, &host);
  int rc = getenv("CONCURRENT") ? 0 : roundtrip("ahb", m, b, host, data_fd);
  // also the dma-buf import of the same fd
  VkMemoryFdPropertiesKHR fp = {VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
  VkResult r = getFdProps(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, data_fd, &fp);
  printf("  dma-buf props of its fd[%d]: %d", data_idx, r); if (!r) types("dmabuf-import", fp.memoryTypeBits); else printf("\n");
  if (!r) {
    printf("== dma-buf fd import of the AHB's fd[%d]\n", data_idx);
    VkBuffer b2 = mkbuf(VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT);
    VkMemoryRequirements rq; vkGetBufferMemoryRequirements(dev, b2, &rq);
    VkImportMemoryFdInfoKHR fi = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, 0, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, dup(data_fd)};
    VkMemoryAllocateInfo a2 = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &fi, LEN, (uint32_t)__builtin_ctz(fp.memoryTypeBits & rq.memoryTypeBits)};
    VkDeviceMemory m2; double t0 = now(); CK(vkAllocateMemory(dev, &a2, 0, &m2)); printf("  import %.0f us\n", (now() - t0) * 1e6);
    CK(vkBindBufferMemory(dev, b2, m2, 0));
    void* h2 = 0; CK(vkMapMemory(dev, m2, 0, LEN, 0, &h2));
    t0 = now(); volatile uint32_t s = 0; for (size_t i = 0; i < LEN / 4; i++) s += ((uint32_t*)h2)[i];
    printf("  vkMapMemory view read %.2f GB/s\n", LEN / (now() - t0) / 1e9);
    if (getenv("CONCURRENT")) { g_mem = m2; rc |= concurrent(h2, data_fd); }
    else rc |= roundtrip("dma-buf import", m2, b2, h2, data_fd);
  }
  return rc;
}

int main(int argc, char** argv) {
  setvbuf(stdout, 0, _IONBF, 0);
  if (getenv("MIB")) LEN = atoi(getenv("MIB")) << 20;
  if (argc > 1) g_usage = strtoull(argv[1], 0, 0);
  const char* iext[] = {VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME};
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, 0, "poolspike", 0, 0, 0, VK_API_VERSION_1_1};
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, 0, 0, &app, 0, 0, 2, iext};
  CK(vkCreateInstance(&ici, 0, &inst));
  uint32_t n = 1; vkEnumeratePhysicalDevices(inst, &n, &pd);
  VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(pd, &pp);
  printf("%s driver 0x%x\n", pp.deviceName, pp.driverVersion);
  vkGetPhysicalDeviceMemoryProperties(pd, &mp);
  for (uint32_t i = 0; i < mp.memoryTypeCount; i++) printf(" type %u heap %u flags 0x%x\n", i, mp.memoryTypes[i].heapIndex, mp.memoryTypes[i].propertyFlags);
  uint32_t ne = 0; vkEnumerateDeviceExtensionProperties(pd, 0, &ne, 0);
  VkExtensionProperties* ep = calloc(ne, sizeof *ep); vkEnumerateDeviceExtensionProperties(pd, 0, &ne, ep);
  printf("memory extensions:"); for (uint32_t i = 0; i < ne; i++) if (strstr(ep[i].extensionName, "memory")) printf(" %s", ep[i].extensionName); printf("\n");
  const char* dext[] = {"VK_KHR_external_memory", "VK_KHR_external_memory_fd", "VK_EXT_external_memory_dma_buf",
    "VK_ANDROID_external_memory_android_hardware_buffer", "VK_EXT_queue_family_foreign", "VK_KHR_dedicated_allocation",
    "VK_KHR_get_memory_requirements2", "VK_KHR_sampler_ycbcr_conversion", "VK_KHR_maintenance1", "VK_KHR_bind_memory2"};
  float pr = 1; VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, 0, 0, 0, 1, &pr};
  qf = 0;
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, 0, 0, 1, &qci, 0, 0, 10, dext};
  CK(vkCreateDevice(pd, &dci, 0, &dev));
  vkGetDeviceQueue(dev, 0, 0, &q);
  getFd = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(dev, "vkGetMemoryFdKHR");
  getFdProps = (PFN_vkGetMemoryFdPropertiesKHR)vkGetDeviceProcAddr(dev, "vkGetMemoryFdPropertiesKHR");
  ahbProps = (PFN_vkGetAndroidHardwareBufferPropertiesANDROID)vkGetDeviceProcAddr(dev, "vkGetAndroidHardwareBufferPropertiesANDROID");
  int a = test_export(VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, "dma-buf");
  int b = test_export(VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT, "opaque-fd");
  int c = test_ahb();
  printf("RESULT dma-buf %s, opaque-fd %s, ahb %s\n", a ? "FAIL" : "ok", b ? "FAIL" : "ok", c ? "FAIL" : "ok");
  return 0;
}
