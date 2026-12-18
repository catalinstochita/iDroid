// SPDX-License-Identifier: GPL-3.0-or-later

// Run the loader's TSD stub on arm64 without a firmware image.
#include "../../kernel/loader.cpp"

using namespace idroid;

// Execute a single read into x8 with the guest's TLS convention. Return the
// value and x18, checking that the branch through the stub preserved NZCV.
struct Result { uint64_t value, x18; };
extern "C" Result read_tsd(const void* site, ThreadHost* th, uint64_t scratch);
asm(R"(
.text
.balign 4
read_tsd:
    stp x18, x30, [sp, #-16]!
    mrs x9, tpidr_el0
    msr tpidr_el0, x1
    mov x18, x2
    cmp x2, #0
    mrs x10, nzcv
    blr x0
    mrs x11, nzcv
    cmp x10, x11
    csel x0, x8, xzr, eq
    mov x1, x18
    msr tpidr_el0, x9
    ldp x18, x30, [sp], #16
    ret
)");

int main() {
  if (!loader::is_tsd_read(0xaa1203e8u) ||  // mov x8, x18
      loader::is_tsd_read(0xaa1203f2u) ||   // mov x18, x18
      loader::is_tsd_read(0xaa1203ffu) ||   // mov xzr, x18
      loader::is_tsd_read(0x2a1203e8u) ||   // mov w8, w18
      loader::is_tsd_read(0xaa1103e8u)) {   // mov x8, x17
    puts("FAIL TSD instruction matching");
    return 1;
  }
  const size_t size = getpagesize();
  void* mem = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (mem == MAP_FAILED) return 1;
  auto* code = static_cast<uint32_t*>(mem);
  const uint64_t site = reinterpret_cast<uint64_t>(mem);
  code[1] = 0xd65f03c0u;  // ret
  if (!loader::emit_tsd_read(code + 2, site, 8, code)) return 1;
  __builtin___clear_cache(static_cast<char*>(mem), static_cast<char*>(mem) + size);
  if (mprotect(mem, size, PROT_READ | PROT_EXEC)) return 1;

  ThreadHost threads[2]{};
  const uint64_t values[] = {0, 0x40, 0x90, 0x494, site};
  for (auto& th : threads) {
    th.tsd = reinterpret_cast<uint64_t>(&th.tsd);
    for (uint64_t scratch : values) {
      Result r = read_tsd(mem, &th, scratch);
      if (r.value != th.tsd || r.x18 != scratch) {
        printf("FAIL TSD read with x18 = %#llx\n", (unsigned long long)scratch);
        return 1;
      }
    }
  }
  munmap(mem, size);
  puts("ok TSD reads follow ThreadHost and preserve x18");
  return 0;
}
