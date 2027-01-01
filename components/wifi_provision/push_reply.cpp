#include "push_reply.hpp"

#include <cstring>
#include <string>

namespace wifi_provision {

bool send_refusal(httpd_req_t* req, const char* status, const char* reason) {
  const std::string reply = std::string("HTTP/1.1 ") + status +
                            "\r\nContent-Type: text/plain\r\nContent-Length: " +
                            std::to_string(std::strlen(reason)) + "\r\n\r\n" +
                            reason;
  return httpd_send(req, reply.data(), reply.size()) ==
         static_cast<int>(reply.size());
}

}  // namespace wifi_provision
