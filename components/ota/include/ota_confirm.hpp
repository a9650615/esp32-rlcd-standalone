#pragma once

#include <cstdint>
#include <string>

namespace ota {

// A network push waits here for someone at the board to accept it.
//
// The upload endpoint listens whenever the board is on the network, so nothing
// has to be pressed to make a push possible - but a device that reflashes
// itself because a request arrived is a device anyone on the LAN can reflash.
// This is the authorisation, and it is deliberately a physical one: the board
// shows what is being offered and two buttons answer.
//
// Nothing is erased and nothing is written while this is pending. A rejection
// or a timeout leaves the running firmware untouched.
enum class ConfirmResult : uint8_t {
  Accepted,
  Rejected,
  TimedOut,
  // The connection ended mid-wait (its probe reported it gone), from either
  // side: the pusher closed it, or the board lost its Wi-Fi.
  Disconnected,
};

// Shows or hides the prompt. `peer` is the pushing machine's address and
// `version` is read from the image's own descriptor (see request_confirm).
// `remaining_s` is the answer window still open, whole seconds rounded up;
// the wait re-invokes the handler with `showing == true` once a second with
// a decreasing value so the prompt (and its countdown) is re-asserted for
// the whole window instead of depending on one publish surviving. It is 0
// when hiding. `request` identifies this wait and goes back into
// answer_confirm(); 0 when hiding.
using ConfirmPromptHandler = void (*)(bool showing, const std::string& peer,
                                      const std::string& version,
                                      uint32_t remaining_s, uint32_t request);

// Liveness probe for the peer, consulted every wait slice (100 ms). Return
// false to cancel the wait as Disconnected. `ctx` is handed back verbatim.
// Null probe (the default) means "cannot tell" and the wait behaves exactly
// as the old single semaphore take did, slices aside.
using ConfirmPeerAlive = bool (*)(void* ctx);

// Blocks the calling task - the HTTP handler - until answered, the peer is
// reported gone, or the timeout elapses. `peer` is shown on the prompt so
// the answer is about a specific request rather than an abstract one.
//
// `waited_ms`, when given, receives how long the wait really took.
//
// One at a time: a second call while another is pending is rejected outright
// rather than queued, so two pushes cannot race for one confirmation.
ConfirmResult request_confirm(const std::string& peer,
                              const std::string& version,
                              uint32_t timeout_ms,
                              ConfirmPeerAlive peer_alive = nullptr,
                              void* peer_ctx = nullptr,
                              uint32_t* waited_ms = nullptr);

// True while a prompt is on screen. The input layer checks this to know that
// the buttons currently mean yes and no.
bool confirm_pending();

// Answers the prompt for `request`. Called from the LVGL thread on a button
// event. The first answer stands; one for any other request, or with nothing
// pending, does nothing.
void answer_confirm(uint32_t request, bool accepted);

// Set once at startup, to whatever puts the prompt on the panel and takes it
// away again. Same indirection as the progress handler: the ota component must
// not depend on the snapshot owner.
void set_confirm_prompt_handler(ConfirmPromptHandler handler);

}  // namespace ota
