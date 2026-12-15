#ifndef XBDM_GDB_BRIDGE_GDB_BRIDGE_H
#define XBDM_GDB_BRIDGE_GDB_BRIDGE_H

#include <atomic>
#include <boost/asio/thread_pool.hpp>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

class GDBPacket;
class GDBTransport;
class NotificationExecutionStateChanged;
class NotificationBreakpoint;
class NotificationWatchpoint;
class NotificationSingleStep;
class NotificationException;
class Thread;
class XBDMContext;
class XBDMDebugger;
class XBDMNotification;

class GDBBridge : public std::enable_shared_from_this<GDBBridge> {
 public:
  enum BreakpointType {
    BP_INVALID = -1,
    BP_SOFTWARE = 0,
    BP_HARDWARE,
    BP_WRITE,
    BP_READ,
    BP_ACCESS,
  };

 public:
  //! How long to wait after an S_STOPPED notification for a thread-specific
  //! notification (break, watchpoint, etc...) before falling back to
  //! interrogating the debugger for the stopped thread.
  static constexpr std::chrono::milliseconds kStopPacketGracePeriod{100};

 public:
  //! Constructs a new bridge.
  //!
  //! \param executor - Executor used to run deferred tasks. If null, stop
  //!                   packets for S_STOPPED notifications are sent
  //!                   immediately rather than after kStopPacketGracePeriod.
  explicit GDBBridge(
      std::shared_ptr<XBDMContext> xbdm_context,
      std::shared_ptr<XBDMDebugger> debugger,
      std::shared_ptr<boost::asio::thread_pool> executor = nullptr);

  void Stop();

  bool HandlePacket(const GDBPacket& packet);

  bool AddTransport(std::shared_ptr<GDBTransport> transport);
  [[nodiscard]] bool HasGDBClient() const;

 private:
  void HandleDeprecatedCommand(const GDBPacket& packet);

  void HandleInterruptRequest(const GDBPacket& packet);
  void HandleEnableExtendedMode(const GDBPacket& packet);
  void HandleQueryHaltReason(const GDBPacket& packet);
  void HandleArgv(const GDBPacket& packet);
  void HandleBCommandGroup(const GDBPacket& packet);
  void HandleBackwardContinue(const GDBPacket& packet);
  void HandleBackwardStep(const GDBPacket& packet);
  void HandleContinue(const GDBPacket& packet);
  void HandleContinueWithSignal(const GDBPacket& packet);
  void HandleDetach(const GDBPacket& packet);
  void HandleFileIO(const GDBPacket& packet);
  void HandleReadGeneralRegisters(const GDBPacket& packet);
  void HandleWriteGeneralRegisters(const GDBPacket& packet);
  void HandleSelectThreadForCommandGroup(const GDBPacket& packet);
  void HandleStepInstruction(const GDBPacket& packet);
  void HandleSignalStep(const GDBPacket& packet);
  void HandleKill(const GDBPacket& packet);
  void HandleReadMemory(const GDBPacket& packet);
  void HandleWriteMemory(const GDBPacket& packet);
  void HandleReadRegister(const GDBPacket& packet);
  void HandleWriteRegister(const GDBPacket& packet);
  void HandleReadQuery(const GDBPacket& packet);
  void HandleWriteQuery(const GDBPacket& packet);
  void HandleRestartSystem(const GDBPacket& packet);
  void HandleSingleStep(const GDBPacket& packet);
  void HandleSingleStepWithSignal(const GDBPacket& packet);
  void HandleSearchBackward(const GDBPacket& packet);
  void HandleCheckThreadAlive(const GDBPacket& packet);
  void HandleExtendedVCommand(const GDBPacket& packet);
  void HandleWriteMemoryBinary(const GDBPacket& packet);
  void HandleRemoveBreakpointType(const GDBPacket& packet);
  void HandleInsertBreakpointType(const GDBPacket& packet);

  void SendOK() const;
  void SendEmpty() const;
  void SendError(uint8_t error) const;

  bool SendThreadStopPacket(const std::shared_ptr<Thread>& thread);
  [[nodiscard]] int32_t GetThreadIDForCommand(char command) const;
  //! Returns the thread a "p" or "P" packet applies to, sending an error
  //! reply and returning nullptr if there is none.
  std::shared_ptr<Thread> GetThreadForRegisterCommand(const GDBPacket& packet);
  [[nodiscard]] std::shared_ptr<Thread> GetThreadForCommand(char command) const;

  void HandleQueryAttached(const GDBPacket& packet);
  void HandleQuerySupported(const GDBPacket& packet);
  void HandleQueryThreadExtraInfo(const GDBPacket& packet);
  void HandleThreadInfoStart();
  void HandleThreadInfoContinue();
  void SendThreadInfoBuffer(bool send_all = true);
  void HandleQueryTraceStatus();
  void HandleQueryCurrentThreadID();
  void HandleFeaturesRead(const GDBPacket& packet);

  void HandleVContQuery();
  void HandleVCont(const std::string& args);

  void OnNotification(const std::shared_ptr<XBDMNotification>&);
  void OnExecutionStateChanged(
      const std::shared_ptr<NotificationExecutionStateChanged>&);
  void OnBreakpoint(const std::shared_ptr<NotificationBreakpoint>&);
  void OnWatchpoint(const std::shared_ptr<NotificationWatchpoint>&);
  void OnSingleStep(const std::shared_ptr<NotificationSingleStep>&);
  void OnException(const std::shared_ptr<NotificationException>&);

  void MarkWaitingForStopPacket();
  //! Abandons a wait started by MarkWaitingForStopPacket (e.g., because the
  //! target could not be resumed).
  void CancelWaitingForStopPacket();
  //! Sends an error reply in place of the stop reply GDB is waiting for, if it
  //! has not already been sent. GDB treats the error as the stop.
  void SendErrorInsteadOfStopPacket(uint8_t error);

  //! Sends a stop packet for the debugger's active thread if GDB is still
  //! waiting on one after a stop with the given generation.
  void SendFallbackStopPacket(uint32_t stop_generation);

  //! Sends a stop packet for the given thread if GDB is waiting on one and (if
  //! given) no stop packet has been sent since stop_generation.
  void SendStopPacketIfWaiting(
      const std::shared_ptr<Thread>& thread,
      std::optional<uint32_t> stop_generation = std::nullopt);

 private:
  std::shared_ptr<GDBTransport> gdb_;
  std::shared_ptr<XBDMDebugger> debugger_;
  std::shared_ptr<XBDMContext> xbdm_;
  std::shared_ptr<boost::asio::thread_pool> executor_;

  std::map<char, int> thread_id_for_command_;

  std::vector<int32_t> thread_info_buffer_;

  //! Guarded by stop_packet_lock_.
  int notification_handler_id_{0};

  bool send_thread_events_{false};
  std::atomic<bool> waiting_on_stop_packet_{false};
  //! Set when any execution state notification is received after
  //! waiting_on_stop_packet_ is set. Thread-specific stop notifications
  //! received before then belong to an earlier stop. Guarded by
  //! stop_packet_lock_.
  bool execution_state_changed_since_waiting_{false};
  //! Incremented on every S_STOPPED notification, whenever a stop packet is
  //! sent or awaited, and when the bridge is stopped, invalidating any pending
  //! fallback stop packet.
  std::atomic<uint32_t> stop_generation_{0};
  //! Serializes sending of stop packets in response to notifications, which
  //! may originate on the notification thread or the executor.
  std::mutex stop_packet_lock_;
};

#endif  // XBDM_GDB_BRIDGE_GDB_BRIDGE_H
