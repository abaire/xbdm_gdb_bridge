#include "signaling_base.h"

#include <sys/fcntl.h>
#include <unistd.h>

#include <cassert>

SignalingBase::SignalingBase(const std::string& name) : SelectableBase(name) {
  if (pipe(pipe_fds_) == -1) {
    assert(!"Failed to create pipe for TaskConnection");
  }
  // Make the read end non-blocking so we can drain it.
  fcntl(pipe_fds_[0], F_SETFL, O_NONBLOCK);
  // Make the write end non-blocking so that signaling never blocks while
  // holding pipe_lock_. If the pipe is full, a wakeup is already pending.
  fcntl(pipe_fds_[1], F_SETFL, O_NONBLOCK);
}

SignalingBase::~SignalingBase() {
  const std::lock_guard lock(pipe_lock_);
  for (int& pipe_fd : pipe_fds_) {
    if (pipe_fd >= 0) {
      close(pipe_fd);
      pipe_fd = -1;
    }
  }
  for (int fd : deferred_close_fds_) {
    close(fd);
  }
  deferred_close_fds_.clear();
}

void SignalingBase::SignalProcessingNeeded() const {
  const std::lock_guard lock(pipe_lock_);
  if (pipe_fds_[1] < 0) {
    return;
  }

  char ignored = 'a';
  write(pipe_fds_[1], &ignored, 1);
}

int SignalingBase::Select(fd_set& read_fds, fd_set&, fd_set&) {
  const std::lock_guard lock(pipe_lock_);
  if (pipe_fds_[0] < 0) {
    return -1;
  }

  // Add our read descriptor to the set
  FD_SET(pipe_fds_[0], &read_fds);
  return pipe_fds_[0];
}

bool SignalingBase::Process(const fd_set& read_fds, const fd_set&,
                            const fd_set&) {
  const std::lock_guard lock(pipe_lock_);
  if (pipe_fds_[0] < 0) {
    return false;
  }

  // Discard any read signals.
  if (FD_ISSET(pipe_fds_[0], &read_fds)) {
    char buffer[128];
    while (read(pipe_fds_[0], buffer, sizeof(buffer)) > 0) {
    }
  }

  return true;
}

void SignalingBase::Close() {
  is_shutdown_ = true;
  const std::lock_guard lock(pipe_lock_);
  if (pipe_fds_[1] >= 0) {
    // Wake the SelectThread so that it notices the closure and removes this
    // selectable, at which point the descriptors are actually released.
    char ignored = 'a';
    write(pipe_fds_[1], &ignored, 1);
  }

  for (int& pipe_fd : pipe_fds_) {
    if (pipe_fd >= 0) {
      deferred_close_fds_.push_back(pipe_fd);
      pipe_fd = -1;
    }
  }
}

void SignalingBase::NotifyRemoved() { CloseDeferredDescriptors(); }

void SignalingBase::DeferClose(int fd) {
  if (fd < 0) {
    return;
  }
  const std::lock_guard lock(pipe_lock_);
  deferred_close_fds_.push_back(fd);
}

void SignalingBase::CloseDeferredDescriptors() {
  std::vector<int> fds;
  {
    const std::lock_guard lock(pipe_lock_);
    fds.swap(deferred_close_fds_);
  }
  for (int fd : fds) {
    close(fd);
  }
}
