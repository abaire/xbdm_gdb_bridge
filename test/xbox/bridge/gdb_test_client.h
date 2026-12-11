#ifndef XBDM_GDB_BRIDGE_TEST_XBOX_BRIDGE_GDB_TEST_CLIENT_H_
#define XBDM_GDB_BRIDGE_TEST_XBOX_BRIDGE_GDB_TEST_CLIENT_H_

#include <chrono>
#include <optional>
#include <string>

#include "net/ip_address.h"

namespace xbdm_gdb_bridge::testing {

//! Minimal synchronous GDB remote serial protocol client.
class GDBTestClient {
 public:
  ~GDBTestClient();

  bool Connect(const IPAddress& address);
  void Close();

  //! Sends a packet containing the given (unescaped) payload.
  bool Send(const std::string& payload);

  //! Sends the out-of-band interrupt (Ctrl-C) byte.
  bool SendInterrupt();

  //! Waits up to `timeout` for the next packet, acknowledging it.
  std::optional<std::string> Receive(std::chrono::milliseconds timeout);

  //! Sends a packet and waits up to `timeout` for the response.
  std::optional<std::string> Request(const std::string& payload,
                                     std::chrono::milliseconds timeout);

 private:
  bool SendRaw(const std::string& data);
  std::optional<std::string> ExtractPacket();

  int socket_{-1};
  std::string buffer_;
};

}  // namespace xbdm_gdb_bridge::testing

#endif  // XBDM_GDB_BRIDGE_TEST_XBOX_BRIDGE_GDB_TEST_CLIENT_H_
