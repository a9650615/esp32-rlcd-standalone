#include "peer_alive.hpp"

#include <cerrno>
#include <cstdint>

#ifdef ESP_PLATFORM
#include <lwip/sockets.h>
#else
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace wifi_provision {

bool ota_peer_alive(void* ctx) {
  if (ctx == nullptr) {
    return true;  // inconclusive: the deadline bounds the wait
  }
  const int sock = static_cast<OtaPeerCtx*>(ctx)->sock;
  if (sock < 0) {
    return true;
  }
  int so_error = 0;
  socklen_t error_len = sizeof(so_error);
  if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &so_error, &error_len) == 0 &&
      so_error != 0) {
    return false;
  }
  fd_set readable;
  FD_ZERO(&readable);
  FD_SET(sock, &readable);
  timeval nap{0, 0};
  if (::select(sock + 1, &readable, nullptr, nullptr, &nap) <= 0) {
    return true;  // nothing readable, or the probe itself was interrupted
  }
  uint8_t byte = 0;
  const int peeked = ::recv(sock, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
  if (peeked > 0) {
    return true;  // pushed bytes still buffered: the peer is mid-upload
  }
  if (peeked == 0) {
    return false;  // orderly EOF: the peer has closed its side
  }
  // EINTR must not read as a loss: a signal landed during the peek, the
  // socket says nothing either way, and the next slice probes again.
  return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
}

}  // namespace wifi_provision
