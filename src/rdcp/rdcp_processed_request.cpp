#include "rdcp_processed_request.h"

#include <chrono>

#include "util/parsing.h"

std::ostream& operator<<(std::ostream& os, RDCPProcessedRequest const& r) {
  return os << r.command_ << ": " << r.status << " " << r.message;
}

void RDCPProcessedRequest::Complete(
    const std::shared_ptr<RDCPResponse>& response) {
  status = response->Status();
  message = response->Message();

  ProcessResponse(response);

  MarkCompleted();
}

void RDCPProcessedRequest::Abandon() {
  status = StatusCode::ERR_ABANDONED;
  MarkCompleted();
}

void RDCPProcessedRequest::MarkCompleted() {
  {
    const std::lock_guard lock(mutex_);
    completed_ = true;
  }
  completed_condition_.notify_all();
}

void RDCPProcessedRequest::WaitUntilCompleted() {
  std::unique_lock lock(mutex_);
  completed_condition_.wait(lock, [this]() { return completed_; });
}

bool RDCPProcessedRequest::WaitUntilCompleted(int max_wait_milliseconds) {
  std::unique_lock lock(mutex_);
  return completed_condition_.wait_for(
      lock, std::chrono::milliseconds(max_wait_milliseconds),
      [this]() { return completed_; });
}
