#ifndef XBDM_GDB_BRIDGE_TEST_MOCK_XBDM_SERVER_MOCK_XBDM_CLIENT_TRANSPORT_H_
#define XBDM_GDB_BRIDGE_TEST_MOCK_XBDM_SERVER_MOCK_XBDM_CLIENT_TRANSPORT_H_

#include <functional>
#include <memory>
#include <vector>

#include "net/ip_address.h"
#include "net/tcp_connection.h"

namespace xbdm_gdb_bridge::testing {

class ClientTransport : public TCPConnection {
 public:
  typedef std::function<void(ClientTransport&)> BytesReceivedHandler;

 public:
  ClientTransport(int sock, const IPAddress& address,
                  BytesReceivedHandler bytes_received_handler);

  std::recursive_mutex& ReadLock() { return read_lock_; }

  std::vector<uint8_t>& ReadBuffer() { return read_buffer_; }

  //! Handles binary data sent after a 204 "send binary data" response.
  typedef std::function<void(ClientTransport&, std::vector<uint8_t>)>
      BinaryReceivedHandler;

  //! The next `size` bytes received are binary data passed to `handler`
  //! instead of being parsed as commands.
  void ExpectBinary(size_t size, BinaryReceivedHandler handler) {
    expected_binary_size_ = size;
    binary_received_handler_ = std::move(handler);
  }
  [[nodiscard]] bool IsExpectingBinary() const {
    return static_cast<bool>(binary_received_handler_);
  }
  [[nodiscard]] size_t ExpectedBinarySize() const {
    return expected_binary_size_;
  }
  //! Returns the pending handler and stops expecting binary data.
  BinaryReceivedHandler TakeBinaryReceivedHandler() {
    auto handler = std::move(binary_received_handler_);
    binary_received_handler_ = nullptr;
    expected_binary_size_ = 0;
    return handler;
  }

 protected:
  void OnBytesRead() override;

 private:
  BytesReceivedHandler bytes_received_handler_;
  size_t expected_binary_size_{0};
  BinaryReceivedHandler binary_received_handler_;
};

}  // namespace xbdm_gdb_bridge::testing

#endif  // XBDM_GDB_BRIDGE_TEST_MOCK_XBDM_SERVER_MOCK_XBDM_CLIENT_TRANSPORT_H_
