#ifndef XBDM_GDB_BRIDGE_SRC_NET_IP_TRANSPORT_H_
#define XBDM_GDB_BRIDGE_SRC_NET_IP_TRANSPORT_H_

#include <list>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "tcp_socket_base.h"

class TCPConnection : public TCPSocketBase {
 public:
  explicit TCPConnection(std::string name, int sock = -1)
      : TCPSocketBase(std::move(name), sock) {}
  TCPConnection(std::string name, int sock, IPAddress address)
      : TCPSocketBase(std::move(name), sock, std::move(address)) {}

  void ShiftReadBuffer(long shift_bytes);
  size_t BytesAvailable();
  void DropReceiveBuffer();
  void DropSendBuffer();

  void Send(const std::vector<uint8_t>& buffer) {
    Send(buffer.data(), buffer.size());
  }
  void Send(const std::string& buffer) {
    Send(reinterpret_cast<uint8_t const*>(buffer.data()), buffer.size());
  }
  void Send(uint8_t const* buffer, size_t len);

  [[nodiscard]] virtual bool HasBufferedData();

  int Select(fd_set& read_fds, fd_set& write_fds, fd_set& except_fds) override;
  bool Process(const fd_set& read_fds, const fd_set& write_fds,
               const fd_set& except_fds) override;

  std::vector<uint8_t>::iterator FirstIndexOf(uint8_t element);
  std::vector<uint8_t>::iterator FirstIndexOf(std::string& pattern);
  std::vector<uint8_t>::iterator FirstIndexOf(
      const std::vector<uint8_t>& pattern);

  //! Closes the connection once all buffered data has been sent.
  void FlushAndClose();

 protected:
  virtual void OnBytesRead() {}

  virtual bool DoReceive();
  virtual void DoSend();

 protected:
  // Lock ordering: socket_lock_ must be acquired before write_lock_ or
  // read_lock_ when more than one is held.
  std::recursive_mutex read_lock_;
  std::vector<uint8_t> read_buffer_;
  std::recursive_mutex write_lock_;
  std::vector<uint8_t> write_buffer_;

  //! Flags that this connection should be closed after all data is written.
  bool close_after_flush_{false};
};

#endif  // XBDM_GDB_BRIDGE_SRC_NET_IP_TRANSPORT_H_
