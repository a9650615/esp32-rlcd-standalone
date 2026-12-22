// A push's refusal over a real TCP connection, against an httpd that behaves
// like ESP-IDF 5.5.2's: httpd_resp_send() writes head, blank line and body one
// by one, and httpd_resp_send_err() then puts TCP_NODELAY back and returns the
// result of that.
#include "push_reply.hpp"
#include "test_support.hpp"

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <iostream>
#include <string>

struct httpd_req_t {
  int fd = -1;
  std::string status = "200 OK";
  bool send_fails = false;
  // The peer hangs up on the first thing it receives, as one that only wants
  // the status does, and lwIP drops the connection.
  bool peer_leaves_on_reply = false;
};

// What esp_http_server gives every write to: the bytes sent, or negative.
int httpd_send(httpd_req_t* req, const char* data, size_t length) {
  if (req->send_fails) return -1;
  const ssize_t sent = send(req->fd, data, length, MSG_NOSIGNAL);
  if (req->peer_leaves_on_reply && req->fd >= 0) {
    close(req->fd);
    req->fd = -1;
  }
  return static_cast<int>(sent);
}

esp_err_t httpd_resp_set_status(httpd_req_t* req, const char* status) {
  req->status = status;
  return ESP_OK;
}
esp_err_t httpd_resp_set_type(httpd_req_t*, const char*) { return ESP_OK; }
esp_err_t httpd_resp_send(httpd_req_t* req, const char* body, ssize_t) {
  const std::string head = "HTTP/1.1 " + req->status +
                           "\r\nContent-Type: text/plain\r\nContent-Length: " +
                           std::to_string(std::string(body).size()) + "\r\n";
  for (const std::string& part : {head, std::string("\r\n"), std::string(body)}) {
    if (httpd_send(req, part.data(), part.size()) < 0) return ESP_FAIL;
  }
  return ESP_OK;
}
esp_err_t httpd_resp_send_err(httpd_req_t* req, httpd_err_code_t,
                              const char* message) {
  req->status = "403 Forbidden";
  const esp_err_t sent = httpd_resp_send(req, message, HTTPD_RESP_USE_STRLEN);
  const int off = 0;
  if (setsockopt(req->fd, IPPROTO_TCP, TCP_NODELAY, &off, sizeof(off)) < 0) {
    return ESP_ERR_INVALID_STATE;
  }
  return sent;
}

namespace {

struct Connection {
  httpd_req_t req;
  int peer = -1;
  Connection() {
    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in at{};
    at.sin_family = AF_INET;
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t size = sizeof(at);
    bind(listener, reinterpret_cast<sockaddr*>(&at), size);
    listen(listener, 1);
    getsockname(listener, reinterpret_cast<sockaddr*>(&at), &size);
    peer = socket(AF_INET, SOCK_STREAM, 0);
    connect(peer, reinterpret_cast<sockaddr*>(&at), size);
    req.fd = accept(listener, nullptr, nullptr);
    close(listener);
  }
  ~Connection() {
    if (req.fd >= 0) close(req.fd);
    close(peer);
  }
  std::string received() {
    shutdown(req.fd, SHUT_WR);
    std::string all;
    char text[128];
    for (ssize_t n; (n = recv(peer, text, sizeof(text), 0)) > 0;) {
      all.append(text, n);
    }
    return all;
  }
};

}  // namespace

HOST_TEST(refusal_counts_as_sent_when_the_pusher_hangs_up_on_it) {
  Connection connection;
  connection.req.peer_leaves_on_reply = true;
  const bool sent = wifi_provision::send_refusal(&connection.req,
                                                 "403 Forbidden", "timed out");
  EXPECT_TRUE(connection.received() ==
              "HTTP/1.1 403 Forbidden\r\nContent-Type: text/plain\r\n"
              "Content-Length: 9\r\n\r\ntimed out");
  EXPECT_TRUE(sent);
}

HOST_TEST(refusal_that_could_not_be_sent_is_reported) {
  Connection connection;
  connection.req.send_fails = true;
  EXPECT_TRUE(!wifi_provision::send_refusal(&connection.req, "403 Forbidden",
                                            "timed out"));
}
