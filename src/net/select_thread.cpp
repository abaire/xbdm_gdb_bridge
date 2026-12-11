#include "select_thread.h"

#include <fcntl.h>
#include <sys/socket.h>

#include <chrono>
#include <future>
#include <string>
#include <system_error>
#include <unordered_set>
#include <utility>

#include "util/logging.h"
#include "util/thread_debug_util.h"
#include "util/timer.h"

static constexpr int kQuiescenseTimeoutMicroseconds = 10000;

SelectThread::SelectThread(std::string debug_name)
    : select_signaller_(std::make_shared<TaskConnection>("SelectSignaller")),
      debug_name_(std::move(debug_name)) {}

SelectThread::~SelectThread() { Stop(); }

void SelectThread::ThreadMainBootstrap(SelectThread* instance) {
  debug::SetCurrentThreadName(instance->debug_name_);
  instance->ThreadMain();
}

namespace {

void FutureTimeToTimevalTimeout(
    struct timeval& timeout,
    const std::chrono::steady_clock::time_point& timestamp) {
  auto now = std::chrono::steady_clock::now();
  auto remaining = timestamp - now;
  if (remaining.count() <= 0) {
    // Time has already expired, so don't block. Use a zero-timeout.
    timeout.tv_sec = 0;
    timeout.tv_usec = 0;
    return;
  }

  auto secs = std::chrono::duration_cast<std::chrono::seconds>(remaining);
  auto usecs =
      std::chrono::duration_cast<std::chrono::microseconds>(remaining - secs);
  timeout.tv_sec = secs.count();
  timeout.tv_usec = usecs.count();
}

//! Returns a description of any descriptors in the given sets that are in state
//! EBADF.
std::string DescribeInvalidDescriptors(const fd_set& read_fds,
                                       const fd_set& write_fds,
                                       const fd_set& except_fds, int max_fd) {
  std::string ret;
  for (int fd = 0; fd <= max_fd; ++fd) {
    if (!FD_ISSET(fd, &read_fds) && !FD_ISSET(fd, &write_fds) &&
        !FD_ISSET(fd, &except_fds)) {
      continue;
    }
    if (fcntl(fd, F_GETFD) < 0 && errno == EBADF) {
      ret += ret.empty() ? " (invalid fds: " : ", ";
      ret += std::to_string(fd);
    }
  }
  if (!ret.empty()) {
    ret += ')';
  }
  return ret;
}

}  // namespace

void SelectThread::ThreadMain() {
  fd_set recv_fds;
  fd_set send_fds;
  fd_set except_fds;

  static constexpr int kMinSleepMilliseconds = 1;

  while (running_) {
    FD_ZERO(&recv_fds);
    FD_ZERO(&send_fds);
    FD_ZERO(&except_fds);

    int max_fd = -1;
    std::optional<std::chrono::steady_clock::time_point> soonest_scheduled =
        std::nullopt;

    ApplyAndEraseIf([&max_fd, &soonest_scheduled, &recv_fds, &send_fds,
                     &except_fds](const auto& entry) {
      int conn_max_fd = entry->Select(recv_fds, send_fds, except_fds);
      if (conn_max_fd < 0) {
        return entry->IsShutdown();
      }

      max_fd = std::max(max_fd, conn_max_fd);

      auto conn_event_time = entry->GetNextEventTime();
      if (conn_event_time) {
        if (!soonest_scheduled || *conn_event_time < *soonest_scheduled) {
          soonest_scheduled = conn_event_time;
        }
      }

      return false;
    });

    if (max_fd < 0) {
      WaitMilliseconds(kMinSleepMilliseconds);
      assert(!"There should always be at least the signaller");
      continue;
    }

    struct timeval timeout{0};
    struct timeval* timeout_ptr = nullptr;

    bool has_fences = false;
    {
      std::lock_guard lock(fence_mutex_);
      has_fences = !pending_fences_.empty();
    }

    if (has_fences) {
      timeout.tv_usec = kQuiescenseTimeoutMicroseconds;
      timeout_ptr = &timeout;
    } else if (soonest_scheduled) {
      FutureTimeToTimevalTimeout(timeout, *soonest_scheduled);
      timeout_ptr = &timeout;
    }

    int fds =
        select(max_fd + 1, &recv_fds, &send_fds, &except_fds, timeout_ptr);

    if (fds < 0) {
      int err = errno;
      if (err == EINTR) {
        continue;
      }

      LOG(error) << debug_name_ << " select failed " << err << " - "
                 << std::generic_category().message(err)
                 << (err == EBADF ? DescribeInvalidDescriptors(
                                        recv_fds, send_fds, except_fds, max_fd)
                                  : std::string());
      // TODO: Determine if this would ever be recoverable.
      WaitMilliseconds(kMinSleepMilliseconds);
      continue;
    }

    ApplyAndEraseIf([&recv_fds, &send_fds, &except_fds](const auto& entry) {
      return !entry->Process(recv_fds, send_fds, except_fds);
    });

    if (has_fences && !fds) {
      std::lock_guard lock(fence_mutex_);
      for (auto& fence : pending_fences_) {
        fence.set_value();
      }
      pending_fences_.clear();
    }
  }
}

void SelectThread::AwaitQuiescence() {
  std::promise<void> fence;
  auto future = fence.get_future();
  {
    std::lock_guard lock(fence_mutex_);
    pending_fences_.push_back(std::move(fence));
  }
  select_signaller_->SignalProcessingNeeded();
  future.wait();
}

void SelectThread::ApplyAndEraseIf(
    const std::function<bool(const std::shared_ptr<SelectableBase>&)>& func) {
  {
    std::list<std::shared_ptr<SelectableBase>> entries_to_service;
    {
      const std::lock_guard lock(selectables_lock_);
      entries_to_service = selectables_;
    }

    std::unordered_set<std::shared_ptr<SelectableBase>> entries_to_remove;
    for (auto& entry : entries_to_service) {
      if (!entry || func(entry)) {
        entries_to_remove.insert(entry);
        if (entry) {
          entry->NotifyRemoved();
        }
      }
    }

    if (entries_to_remove.empty()) {
      return;
    }

    std::list<std::function<void()>> callbacks;
    {
      const std::lock_guard lock(selectables_lock_);
      std::erase_if(selectables_, [&entries_to_remove](const auto& item) {
        return !item || entries_to_remove.count(item);
      });

      for (const auto& entry : entries_to_remove) {
        auto it = close_callbacks_.find(entry);
        if (it != close_callbacks_.end()) {
          callbacks.emplace_back(std::move(it->second));
          close_callbacks_.erase(it);
        }
      }
    }

    // Invoke callbacks without holding selectables_lock_ so they may safely
    // acquire their own locks or call back into this SelectThread.
    for (auto& callback : callbacks) {
      if (callback) {
        callback();
      }
    }
  }
}

void SelectThread::Start() {
  running_ = true;
  AddConnection(select_signaller_);
  thread_ = std::thread(ThreadMainBootstrap, this);
}

void SelectThread::Stop() {
  select_signaller_->Post([this] { running_ = false; });
  if (thread_.joinable()) {
    thread_.join();
  }
}

void SelectThread::AddConnection(const std::shared_ptr<SelectableBase>& conn) {
  assert(conn && "Invalid connection passed to AddConnection");
  {
    const std::lock_guard lock(selectables_lock_);
    selectables_.emplace_back(conn);
  }

  std::string conn_name = conn->Name();

  select_signaller_->Post([this, conn_name] {});
}

void SelectThread::AddConnection(const std::shared_ptr<SelectableBase>& conn,
                                 std::function<void()> on_close) {
  const std::lock_guard lock(selectables_lock_);
  AddConnection(conn);
  close_callbacks_[conn] = std::move(on_close);
}
