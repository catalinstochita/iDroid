// SPDX-License-Identifier: GPL-3.0-or-later

// Unit test for the GPU link's Shared pool block reply fields (kernel/gpu_link.h) and
// pool_offset -> (address, length) mapping lifecycle.
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <map>

#include "../../kernel/gpu_link.h"

namespace {

int fails = 0;

void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL: %s\n", what);
    fails++;
  }
}

int make_memfd(size_t size) {
  int fd = static_cast<int>(syscall(SYS_memfd_create, "gpupooltest", 1u /* MFD_CLOEXEC */));
  if (fd < 0) return -1;
  if (ftruncate(fd, static_cast<off_t>(size)) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

bool send_reply(int sock, const idroid::gpulink::Reply& rp, int pass_fd) {
  iovec iov = {const_cast<idroid::gpulink::Reply*>(&rp), sizeof rp};
  alignas(cmsghdr) char ctl[CMSG_SPACE(sizeof(int))];
  msghdr msg = {};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  if (pass_fd >= 0) {
    msg.msg_control = ctl;
    msg.msg_controllen = sizeof ctl;
    cmsghdr* cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &pass_fd, sizeof(int));
  }
  return sendmsg(sock, &msg, MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof rp);
}

bool recv_reply(int sock, idroid::gpulink::Reply* rp, int* got_fd) {
  iovec iov = {rp, sizeof *rp};
  alignas(cmsghdr) char ctl[CMSG_SPACE(sizeof(int))];
  msghdr msg = {};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = ctl;
  msg.msg_controllen = sizeof ctl;
  ssize_t n = recvmsg(sock, &msg, MSG_CMSG_CLOEXEC);
  *got_fd = -1;
  for (cmsghdr* cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
    if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
      memcpy(got_fd, CMSG_DATA(cm), sizeof(int));
    }
  }
  return n == static_cast<ssize_t>(sizeof *rp);
}

void test_has_pool_block() {
  idroid::gpulink::Reply rp = {};
  check(!idroid::gpulink::has_pool_block(rp, -1), "empty reply has no pool block");
  check(!idroid::gpulink::has_pool_block(rp, 3), "zero size has no pool block");

  rp.pool_map_size = 2u << 20;
  rp.pool_map_offset = 0;
  check(!idroid::gpulink::has_pool_block(rp, -1), "negative fd rejected");
  check(idroid::gpulink::has_pool_block(rp, 3), "valid pool block accepted");

  rp.pool_map_offset = UINT64_MAX - (1u << 20);
  check(!idroid::gpulink::has_pool_block(rp, 3), "overflowing offset+size rejected");
}

void test_reply_fd_and_map_table() {
  constexpr size_t kPieceLen = 256u << 10;
  constexpr size_t kBlockOffset = 64u << 10;
  constexpr size_t kBlockLen = 128u << 10;
  constexpr uint64_t kPoolOffset = 0x200000;

  int backing = make_memfd(kPieceLen);
  check(backing >= 0, "memfd_create");
  if (backing < 0) return;

  // Write a sentinel at kBlockOffset in the host's view.
  void* host_view = mmap(nullptr, kPieceLen, PROT_READ | PROT_WRITE, MAP_SHARED, backing, 0);
  check(host_view != MAP_FAILED, "host mmap");
  if (host_view == MAP_FAILED) {
    close(backing);
    return;
  }
  uint32_t* host_words = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(host_view) + kBlockOffset);
  host_words[0] = 0xCAFEBABEu;

  int sv[2] = {-1, -1};
  check(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) == 0, "socketpair");
  if (sv[0] < 0) {
    munmap(host_view, kPieceLen);
    close(backing);
    return;
  }

  idroid::gpulink::Reply tx = {};
  tx.result = 0;
  tx.scalars_out = 4;
  tx.pool_offset = kPoolOffset;
  tx.pool_map_offset = kBlockOffset;
  tx.pool_map_size = kBlockLen;
  tx.out[1] = kPoolOffset;
  tx.out[2] = kBlockLen;
  tx.out[3] = 0x4000000000ull;
  check(send_reply(sv[0], tx, backing), "send_reply with SCM_RIGHTS");

  idroid::gpulink::Reply rx = {};
  int got_fd = -1;
  check(recv_reply(sv[1], &rx, &got_fd), "recv_reply");
  check(idroid::gpulink::has_pool_block(rx, got_fd), "received reply has valid pool block");
  check(rx.pool_offset == kPoolOffset, "pool_offset preserved");
  check(rx.pool_map_offset == kBlockOffset, "pool_map_offset preserved");
  check(rx.pool_map_size == kBlockLen, "pool_map_size preserved");

  // Map at an arbitrary VA and record in pool_offset -> (address, length) table.
  struct Entry {
    uint64_t address;
    uint64_t length;
  };
  std::map<uint64_t, Entry> table;
  void* guest_view = mmap(nullptr, rx.pool_map_size, PROT_READ | PROT_WRITE, MAP_SHARED, got_fd,
                          static_cast<off_t>(rx.pool_map_offset));
  close(got_fd);
  check(guest_view != MAP_FAILED, "guest mmap of received fd");
  if (guest_view != MAP_FAILED) {
    table[rx.pool_offset] = {reinterpret_cast<uint64_t>(guest_view), rx.pool_map_size};
    check(madvise(guest_view, rx.pool_map_size, MADV_DONTFORK) == 0,
          "MADV_DONTFORK on pool mapping");
    auto* guest_words = static_cast<uint32_t*>(guest_view);
    check(guest_words[0] == 0xCAFEBABEu, "guest sees host write at pool_map_offset");
    guest_words[1] = 0x12345678u;
    check(host_words[1] == 0x12345678u, "host sees guest write through shared fd");

    // Verify a forked child does not inherit the pool mapping.
    pid_t pid = fork();
    check(pid >= 0, "fork while pool block mapped");
    if (pid == 0) {
      unsigned char vec = 0;
      errno = 0;
      int rc = mincore(guest_view, 4096, &vec);
      _exit(rc == -1 && errno == ENOMEM ? 0 : 1);
    } else if (pid > 0) {
      int status = 0;
      check(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "child does not inherit MADV_DONTFORK pool mapping");
    }

    // Simulate PoolGive: look up by pool_offset, unmap, erase.
    auto it = table.find(kPoolOffset);
    check(it != table.end(), "pool_offset found in table");
    if (it != table.end()) {
      check(munmap(reinterpret_cast<void*>(it->second.address), it->second.length) == 0,
            "munmap on give");
      table.erase(it);
    }
    check(table.empty(), "table empty after give");
  }

  close(sv[0]);
  close(sv[1]);
  munmap(host_view, kPieceLen);
  close(backing);
}

}  // namespace

int main() {
  test_has_pool_block();
  test_reply_fd_and_map_table();
  if (fails) {
    fprintf(stderr, "gpupooltest: %d failures\n", fails);
    return 1;
  }
  printf("gpupooltest: ok\n");
  return 0;
}
