#ifndef XBDM_GDB_BRIDGE_RDCP_PROCESSED_REQUEST_H
#define XBDM_GDB_BRIDGE_RDCP_PROCESSED_REQUEST_H

#include <condition_variable>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "rdcp_request.h"
#include "rdcp_response.h"
#include "rdcp_response_processors.h"
#include "rdcp_status_code.h"

struct RDCPProcessedRequest : public RDCPRequest {
 public:
  explicit RDCPProcessedRequest(std::string command)
      : RDCPRequest(std::move(command)) {}
  RDCPProcessedRequest(std::string command, std::vector<uint8_t> data)
      : RDCPRequest(std::move(command), std::move(data)) {}

  [[nodiscard]] virtual bool IsOK() const { return status == StatusCode::OK; }

  void Complete(const std::shared_ptr<RDCPResponse>& response) final;

  void Abandon() final;

  //! Blocks until the request has been completed or abandoned.
  void WaitUntilCompleted();
  //! Blocks until the request has been completed or abandoned, returning false
  //! if the wait timed out first.
  bool WaitUntilCompleted(int max_wait_milliseconds);

  virtual void ProcessResponse(const std::shared_ptr<RDCPResponse>& response) {}

  friend std::ostream& operator<<(std::ostream&, RDCPProcessedRequest const&);

 public:
  StatusCode status{INVALID};
  std::string message;

 private:
  void MarkCompleted();

 protected:
  std::mutex mutex_;

 private:
  // Guarded by mutex_. Records completion so that a waiter that starts waiting
  // after the request was completed or abandoned does not block forever.
  bool completed_{false};
  std::condition_variable completed_condition_;
};

#endif  // XBDM_GDB_BRIDGE_RDCP_PROCESSED_REQUEST_H
