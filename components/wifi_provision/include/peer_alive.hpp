#pragma once

#include <cstddef>
#include <cstdint>

namespace wifi_provision {

// Context for ota_peer_alive(): the connected socket of the pushing peer,
// plus the body bytes the probe has drained out of that socket while
// waiting (see ota_peer_alive). The handler owns the drained bytes: on an
// accepted confirmation it writes them to the Session first, in wire
// order, before reading more from the socket; on every other exit they
// are simply freed. The buffer lives in PSRAM on device (the image does
// not fit internal RAM) and on the host heap in tests.
struct OtaPeerCtx {
  int sock = -1;
  uint8_t* drained = nullptr;
  std::size_t drained_len = 0;
  std::size_t drained_cap = 0;

  OtaPeerCtx() = default;
  explicit OtaPeerCtx(int sock_) : sock(sock_) {}
  ~OtaPeerCtx();

  OtaPeerCtx(const OtaPeerCtx&) = delete;
  OtaPeerCtx& operator=(const OtaPeerCtx&) = delete;
  OtaPeerCtx(OtaPeerCtx&& other) noexcept;
  OtaPeerCtx& operator=(OtaPeerCtx&& other) noexcept;

  // Frees the drained buffer and resets it. Safe to call repeatedly.
  void reset_drained();

  // Ensures room for `extra` more drained bytes without consuming
  // anything. False on allocation failure.
  bool reserve_drained(std::size_t extra);

  // Appends bytes already read from the wire (in wire order) to the
  // stash. The upload handler uses this for the bytes esp_http_server
  // buffered internally, which a raw socket drain would otherwise skip.
  bool append_drained(const uint8_t* data, std::size_t len);
};

// True while the pushing peer is still there to hear the answer. Matches
// ota::ConfirmPeerAlive (bool(void*)) so request_confirm() can take it
// directly with an OtaPeerCtx.
//
// The probe drains the receive buffer into the context stash instead of
// peeking at it. Peeking cannot answer the liveness question during the
// confirm wait: most of the pushed body sits unread in the buffer for the
// whole wait, so a one-byte MSG_PEEK reads "data" forever - including
// after the peer has closed its side, when the EOF sits behind the
// buffered bytes the handler has not consumed yet and cannot consume
// until the wait ends. Draining to EAGAIN surfaces the real end of the
// stream (0 = orderly EOF, a hard error = RST class loss) while keeping
// every drained byte for the handler, in order, in the stash.
//
// Inconclusive answers stay "still there": no fd, a bad fd, EINTR, EAGAIN
// (everything currently buffered is drained into the stash and the peer
// is simply quiet), an allocation failure before any byte was consumed,
// or any other probe confusion. Only positive proof - EOF or a hard
// socket error - counts as gone; the confirm deadline remains the bound
// on the wait.
bool ota_peer_alive(void* ctx);

}  // namespace wifi_provision
