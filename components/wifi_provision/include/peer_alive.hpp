#pragma once

namespace wifi_provision {

// Context for ota_peer_alive(): the connected socket of the pushing peer.
struct OtaPeerCtx {
  int sock = -1;
};

// True while the pushing peer is still there to hear the answer. Matches
// ota::ConfirmPeerAlive (bool(void*)) so request_confirm() can take it
// directly with an OtaPeerCtx.
//
// A readable socket is not by itself a loss: most of the pushed body sits
// unread in the receive buffer for the whole confirmation wait, so only an
// EOF/RST peek (0 bytes, or a hard error rather than EAGAIN/EWOULDBLOCK/
// EINTR) counts as gone. No event, an interrupted probe, or any other
// inconclusive answer is "still there" - the confirm deadline remains the
// bound on the wait.
bool ota_peer_alive(void* ctx);

}  // namespace wifi_provision
