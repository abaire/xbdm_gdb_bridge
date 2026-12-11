#ifndef XBDM_GDB_BRIDGE_SIGNALLING_BASE_H
#define XBDM_GDB_BRIDGE_SIGNALLING_BASE_H

#include <mutex>
#include <vector>

#include "net/selectable_base.h"

/**
 * A Selectable that provides a nop pipe that may be used to trigger the
 * SelectThread.
 */
class SignalingBase : public SelectableBase {
 public:
  explicit SignalingBase(const std::string& name);
  ~SignalingBase() override;

  int Select(fd_set& read_fds, fd_set&, fd_set&) override;

  bool Process(const fd_set& read_fds, const fd_set&, const fd_set&) override;

  //! Marks this selectable as closed and wakes the SelectThread so that it will
  //! be removed. The underlying file descriptors are not released until
  //! NotifyRemoved() (or destruction), so that they are never closed while the
  //! SelectThread may be blocked in select() on them.
  virtual void Close();

  /**
   * Wake up the selection thread to force Process to be called.
   */
  virtual void SignalProcessingNeeded() const;

  void NotifyRemoved() override;

 protected:
  //! Queues the given file descriptor to be closed once this selectable has
  //! been removed from its SelectThread.
  void DeferClose(int fd);

 private:
  void CloseDeferredDescriptors();

  mutable std::mutex pipe_lock_;
  int pipe_fds_[2]{-1, -1};
  std::vector<int> deferred_close_fds_;
};

#endif  // XBDM_GDB_BRIDGE_SIGNALLING_BASE_H
