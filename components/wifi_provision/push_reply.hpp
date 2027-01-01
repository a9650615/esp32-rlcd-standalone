#pragma once

#include <esp_http_server.h>

namespace wifi_provision {

// Answers a push with an error status and a plain-text reason. True when the
// whole reply was handed to the connection.
//
// One write, so that there is no moment at which the pusher has an answer and
// the board is not done sending it. httpd_resp_send_err() writes the head, the
// blank line and the body separately and then resets a socket option, and
// returns an error if any of that fails. A pusher that hangs up as soon as it
// has the status made a delivered refusal count as never sent.
bool send_refusal(httpd_req_t* req, const char* status, const char* reason);

}  // namespace wifi_provision
