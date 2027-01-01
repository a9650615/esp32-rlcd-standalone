#pragma once

#include <cstddef>
#include <cstdint>

namespace wifi_provision {

enum class PreambleRead : uint8_t { Complete, Closed, TooSlow };

// The image header is 112 bytes sent right behind the request. A minute is
// generous for it, and nobody has been asked anything yet.
inline constexpr int64_t kPreambleDeadlineUs = 60'000'000;

// Reads the first `want` bytes of a push under one total deadline. The bound is
// on the whole read because each received byte restarts the socket's own
// timeout: a slow sender could otherwise hold the only HTTP task and the
// firmware-write permit indefinitely. One read may overrun the deadline by the
// socket timeout.
// `recv` is httpd_req_recv-shaped: >0 bytes, 0 closed, -3 its own timeout.
template <typename Recv, typename NowUs>
PreambleRead read_push_preamble(uint8_t* out, std::size_t want,
                                std::size_t& got, Recv&& recv, NowUs&& now_us) {
  constexpr int kRecvTimedOut = -3;  // HTTPD_SOCK_ERR_TIMEOUT
  const int64_t deadline_us = now_us() + kPreambleDeadlineUs;
  while (got < want) {
    if (now_us() >= deadline_us) return PreambleRead::TooSlow;
    const int received = recv(out + got, want - got);
    if (received == kRecvTimedOut) continue;
    if (received <= 0) return PreambleRead::Closed;
    got += static_cast<std::size_t>(received);
  }
  return PreambleRead::Complete;
}

}  // namespace wifi_provision
