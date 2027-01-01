#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>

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
  // Hard bound on staged bytes (see ota_upload_stash_limit): the probe
  // stores at most this many, then drains-and-counts the rest so a
  // flooding peer cannot pin PSRAM for the whole confirm window - the
  // LVGL countdown that shares the device with this wait needs that
  // memory free. The upload handler always sets it; host tests that do
  // not care leave it unbounded.
  std::size_t drained_limit = std::numeric_limits<std::size_t>::max();
  // Every byte drained from the wire, stored or not. Bytes past the
  // limit are a protocol violation (the peer sent more than the declared
  // remaining body); seeing past them is also what lets the probe still
  // reach a real EOF behind a flood.
  std::size_t drained_total = 0;
  uint8_t* discard_buf = nullptr;
  // How the connection ended, once the probe has seen it end: 0 for an
  // orderly close by the peer, otherwise the socket error.
  bool ended = false;
  int end_errno = 0;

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
  // stash, up to drained_limit; excess bytes are counted in
  // drained_total (and surface as protocol_violation()) but not stored.
  // The upload handler uses this for the bytes esp_http_server buffered
  // internally, which a raw socket drain would otherwise skip.
  bool append_drained(const uint8_t* data, std::size_t len);

  // The peer sent more body bytes than the declared length allows for.
  bool protocol_violation() const {
    return drained_total > drained_limit;
  }
};

// The stash bound for one pushed upload: the declared body past the
// preamble already received, saturated at zero (a declared length
// shorter than the preamble stages nothing), and never above the OTA
// partition size - an absolute ceiling even when the declared length is
// huge or false. A zero partition size (no slot to ask) stages nothing:
// fail closed, the Session could not be created either.
std::size_t ota_upload_stash_limit(std::size_t content_len,
                                   std::size_t preamble_len,
                                   std::size_t partition_size);

// Saturating remaining-body accounting for the handler: bytes staged
// (or drained) can never drive the count below zero, whatever a peer
// sent. The handler rejects protocol_violation() before writing
// anything; this is the belt-and-braces clamp under that check.
std::size_t ota_remaining_after_stash(std::size_t remaining,
                                      std::size_t drained_len);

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
// Past drained_limit the probe stops storing but keeps draining and
// counting (drained_total): a flooding peer neither pins memory nor
// hides its own EOF behind the flood, and the excess surfaces as
// protocol_violation() for the handler to reject through its normal
// failure exit. Exceeding the limit never reads as "gone" by itself.
//
// Inconclusive answers stay "still there": no fd, a bad fd, EINTR, EAGAIN
// (everything currently buffered is drained into the stash and the peer
// is simply quiet), an allocation failure before any byte was consumed,
// or any other probe confusion. Only positive proof - EOF or a hard
// socket error - counts as gone; the confirm deadline remains the bound
// on the wait.
bool ota_peer_alive(void* ctx);

// Whether a connection the probe reported gone died on the board's side rather
// than being closed or reset by the peer. When the station loses its address
// lwIP aborts every connection (ECONNABORTED), and the reset it sends cannot
// leave an unassociated radio - so the peer is still waiting, uninformed.
bool ota_peer_link_lost(const OtaPeerCtx& peer);

}  // namespace wifi_provision
