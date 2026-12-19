#include "peer_alive.hpp"

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <utility>

#ifdef ESP_PLATFORM
#include <esp_heap_caps.h>
#include <lwip/sockets.h>
#else
#include <cstdlib>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace wifi_provision {
namespace {

// One flash page per recv, matching the upload handler's chunk: large
// enough to drain a buffered body in few calls, small enough that the
// reserve-before-recv growth stays ahead of every single read.
constexpr std::size_t kDrainChunkBytes = 4096;

uint8_t* stash_realloc(uint8_t* ptr, std::size_t size) {
#ifdef ESP_PLATFORM
  return static_cast<uint8_t*>(
      heap_caps_realloc(ptr, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
#else
  return static_cast<uint8_t*>(std::realloc(ptr, size));
#endif
}

void stash_free(uint8_t* ptr) {
#ifdef ESP_PLATFORM
  heap_caps_free(ptr);
#else
  std::free(ptr);
#endif
}

// Ensures room for `extra` more drained bytes without consuming anything.
// False means allocation failed before a byte was read, so the caller
// must report "alive" and consume nothing.
bool stash_reserve(OtaPeerCtx& ctx, std::size_t extra) {
  const std::size_t needed = ctx.drained_len + extra;
  if (needed <= ctx.drained_cap) {
    return true;
  }
  std::size_t grown = ctx.drained_cap != 0 ? ctx.drained_cap : 8192;
  while (grown < needed) {
    grown *= 2;
  }
  uint8_t* next = stash_realloc(ctx.drained, grown);
  if (next == nullptr) {
    return false;
  }
  ctx.drained = next;
  ctx.drained_cap = grown;
  return true;
}

}  // namespace

OtaPeerCtx::~OtaPeerCtx() {
  reset_drained();
}

OtaPeerCtx::OtaPeerCtx(OtaPeerCtx&& other) noexcept
    : sock(other.sock),
      drained(std::exchange(other.drained, nullptr)),
      drained_len(std::exchange(other.drained_len, 0)),
      drained_cap(std::exchange(other.drained_cap, 0)) {}

OtaPeerCtx& OtaPeerCtx::operator=(OtaPeerCtx&& other) noexcept {
  if (this != &other) {
    reset_drained();
    sock = other.sock;
    drained = std::exchange(other.drained, nullptr);
    drained_len = std::exchange(other.drained_len, 0);
    drained_cap = std::exchange(other.drained_cap, 0);
  }
  return *this;
}

bool OtaPeerCtx::reserve_drained(std::size_t extra) {
  return stash_reserve(*this, extra);
}

bool OtaPeerCtx::append_drained(const uint8_t* data, std::size_t len) {
  if (len == 0) {
    return true;
  }
  if (!stash_reserve(*this, len)) {
    return false;
  }
  std::memcpy(drained + drained_len, data, len);
  drained_len += len;
  return true;
}

void OtaPeerCtx::reset_drained() {
  stash_free(drained);
  drained = nullptr;
  drained_len = 0;
  drained_cap = 0;
}

bool ota_peer_alive(void* ctx) {
  if (ctx == nullptr) {
    return true;  // inconclusive: the deadline bounds the wait
  }
  OtaPeerCtx& peer = *static_cast<OtaPeerCtx*>(ctx);
  if (peer.sock < 0) {
    return true;
  }
  int so_error = 0;
  socklen_t error_len = sizeof(so_error);
  if (getsockopt(peer.sock, SOL_SOCKET, SO_ERROR, &so_error, &error_len) == 0 &&
      so_error != 0) {
    return false;
  }
  // Drain whatever is buffered into the stash, in wire order, until the
  // socket has no more for now. Only then can the end of the stream be
  // observed: a peer that closed behind its own buffered body reads as
  // data-then-0 here, where a peek would read data forever.
  while (true) {
    if (!stash_reserve(peer, kDrainChunkBytes)) {
      return true;  // cannot stash safely: consume nothing, stay alive
    }
    const int received = ::recv(peer.sock,
                                peer.drained + peer.drained_len,
                                kDrainChunkBytes, MSG_DONTWAIT);
    if (received > 0) {
      peer.drained_len += static_cast<std::size_t>(received);
      continue;
    }
    if (received == 0) {
      return false;  // EOF: the peer closed its side (behind any body)
    }
    // EINTR must not read as a loss: a signal landed during the drain,
    // bytes already drained stay safely in the stash, and the next slice
    // probes again. EAGAIN means everything buffered is now in the stash
    // and the peer is open but quiet. EBADF/ENOTSOCK is the probe's own
    // confusion (a dead descriptor), never proof the peer left.
    if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK ||
        errno == EBADF || errno == ENOTSOCK) {
      return true;
    }
    return false;  // hard socket error (ECONNRESET class): peer gone
  }
}

}  // namespace wifi_provision
