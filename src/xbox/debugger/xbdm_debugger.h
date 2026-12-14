#ifndef XBDM_GDB_BRIDGE_SRC_XBOX_DEBUGGER_DEBUGGER_H_
#define XBDM_GDB_BRIDGE_SRC_XBOX_DEBUGGER_DEBUGGER_H_

#include <condition_variable>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>

#include "debugger_expression_parser.h"
#include "rdcp/types/execution_state.h"
#include "rdcp/types/memory_region.h"
#include "rdcp/types/module.h"
#include "rdcp/types/section.h"
#include "rdcp/xbdm_requests.h"
#include "thread.h"

class XBDMContext;
class XBDMNotification;
struct NotificationVX;
struct NotificationDebugStr;
struct NotificationModuleLoaded;
struct NotificationSectionLoaded;
struct NotificationSectionUnloaded;
struct NotificationThreadCreated;
struct NotificationThreadTerminated;
struct NotificationExecutionStateChanged;
struct NotificationBreakpoint;
struct NotificationWatchpoint;
struct NotificationSingleStep;
struct NotificationException;

//! Must be owned by a std::shared_ptr, as notifications are delivered to it
//! through a weak reference.
class XBDMDebugger : public std::enable_shared_from_this<XBDMDebugger> {
 public:
  static constexpr uint32_t kDefaultHaltAllMaxWaitMilliseconds = 250;
  //! How long HaltAll waits after the target stops for a thread-specific
  //! notification to identify the halted thread before polling every thread.
  static constexpr uint32_t kHaltAllThreadNotificationGracePeriodMilliseconds =
      100;
  static constexpr uint32_t kAttachSafeStateMaxWaitMilliseconds = 250;

  enum class BreakpointType {
    BREAKPOINT,
    READ_WATCH,
    WRITE_WATCH,
    EXECUTE_WATCH,
  };

  enum class LaunchMode {
    NORMAL,                      // Run the application without stopping.
    BREAK_AT_ENTRYPOINT,         // Break before the first application thread is
                                 // created.
    BREAK_AT_APPLICATION_START,  // Break when the first application thread is
                                 // created.
  };

  struct BacktraceFrame {
    uint32_t address;
    bool is_indirect_call;
    std::optional<uint32_t> call_target;
    bool is_suspicious{false};
    uint32_t chain_id{0};
  };

  struct ScopedResume {
    explicit ScopedResume(XBDMDebugger& dbg);
    ~ScopedResume();

    ScopedResume(const ScopedResume& other) = delete;
    ScopedResume(const ScopedResume&& other) = delete;
    ScopedResume& operator=(const ScopedResume& other) = delete;
    ScopedResume& operator=(ScopedResume&& other) = delete;

   private:
    XBDMDebugger& debugger;
    bool should_resume{false};
  };

 public:
  explicit XBDMDebugger(std::shared_ptr<XBDMContext> context);

  bool Attach();
  [[nodiscard]] inline bool IsAttached() const { return is_attached_; }
  void Shutdown();

  bool DebugXBE(
      const std::string& path, bool wait_forever = false,
      LaunchMode launch_mode = LaunchMode::BREAK_AT_APPLICATION_START);
  bool DebugXBE(
      const std::string& path, const std::string& command_line,
      bool wait_forever = false,
      LaunchMode launch_mode = LaunchMode::BREAK_AT_APPLICATION_START);

  [[nodiscard]] std::list<std::shared_ptr<Thread>> Threads();
  [[nodiscard]] std::map<uint32_t, std::shared_ptr<Module>> Modules();
  //! Returns the module map keyed by their start and end virtual memory
  //! addresses.
  [[nodiscard]] std::map<std::pair<uint32_t, uint32_t>, std::shared_ptr<Module>>
  ModuleRanges();
  [[nodiscard]] std::map<uint32_t, std::shared_ptr<Section>> Sections();

  [[nodiscard]] std::shared_ptr<Module> GetModule(
      const std::string& module_name);

  std::vector<uint32_t> GetThreadIDs();

  [[nodiscard]] std::optional<uint32_t> ActiveThreadID();

  [[nodiscard]] std::shared_ptr<Thread> ActiveThread();

  //! Returns an arbitrary thread ID, preferring the active thread.
  [[nodiscard]] std::optional<uint32_t> AnyThreadID();

  [[nodiscard]] std::shared_ptr<Thread> GetAnyThread();

  [[nodiscard]] std::shared_ptr<Thread> GetThread(uint32_t thread_id);

  [[nodiscard]] std::shared_ptr<Thread> GetFirstStoppedThread();

  bool SetActiveThread(uint32_t thread_id);

  bool ContinueAll(bool no_break_on_exception = false);
  bool ContinueThread(uint32_t thread_id, bool no_break_on_exception = false);
  bool HaltAll(
      uint32_t optimistic_max_wait = kDefaultHaltAllMaxWaitMilliseconds);
  //! Like HaltAll, but if execution has been stopped without stopping any
  //! thread (e.g., by an XBDM "stop"), resumes execution so that the halt takes
  //! effect and a stopped thread can be reported.
  bool HaltAllResumingIfNeeded(
      uint32_t optimistic_max_wait = kDefaultHaltAllMaxWaitMilliseconds);
  //! Halts the active thread.
  bool Halt();

  [[nodiscard]] bool Stop() const;
  [[nodiscard]] bool Go() const;

  bool FetchThreads();
  bool FetchModules();
  bool FetchSections(const std::string& module_name);
  bool FetchMemoryMap();
  bool RestartAndAttach(int flags = Reboot::kStop);

  std::vector<BacktraceFrame> GuessBackTrace(uint32_t thread_id);

  //! Steps the active thread by one instruction. If `resume` is false, the
  //! thread is prepared and continued but execution is not resumed, allowing
  //! the caller to continue other threads before calling Go().
  bool StepInstruction(bool resume = true);
  bool StepFunction();

  /**
   * Fetches memory from the remote.
   * @param address - The address to start fetching from.
   * @param length - Number of bytes to retrieve.
   * @param validate - If true, the address and length are checked against known
   *    mapped memory locations prior to fetching the memory in order to avoid
   *    triggering an exception.
   * @return An optional containing a vector of retrieved bytes.
   */
  std::optional<std::vector<uint8_t>> GetMemory(uint32_t address,
                                                uint32_t length,
                                                bool validate = true);
  std::optional<uint32_t> GetDWORD(uint32_t address);
  bool SetMemory(uint32_t address, const std::vector<uint8_t>& data);

  void SetDisplayExpandedBreakpointOutput(bool enable) {
    print_thread_info_on_break_ = enable;
  };

  void SetBreakpointCondition(BreakpointType breakpoint_type, uint32_t address,
                              const std::string& condition);
  void RemoveBreakpointCondition(BreakpointType breakpoint_type,
                                 uint32_t address);
  std::optional<std::string> FindBreakpointCondition(
      BreakpointType breakpoint_type, uint32_t address) const;

  bool AddBreakpoint(uint32_t address);
  bool AddReadWatch(uint32_t address, uint32_t length);
  bool AddWriteWatch(uint32_t address, uint32_t length);
  bool RemoveBreakpoint(uint32_t address);
  bool RemoveReadWatch(uint32_t address, uint32_t length);
  bool RemoveWriteWatch(uint32_t address, uint32_t length);

  bool ValidateMemoryAccess(uint32_t address, uint32_t length,
                            bool is_write = false);

  //! Waits up to max_wait_milliseconds for the target to enter the given
  //! ExecutionState.
  bool WaitForState(ExecutionState s, uint32_t max_wait_milliseconds);

  //! Waits up to max_wait_milliseconds for the target to be in one of the given
  //! ExecutionStates.
  bool WaitForStateIn(const std::set<ExecutionState>& target_states,
                      uint32_t max_wait_milliseconds);

  //! Waits up to max_wait_milliseconds for the target to be in a state other
  //! than one of the ExecutionStates.
  bool WaitForStateNotIn(const std::set<ExecutionState>& banned_states,
                         uint32_t max_wait_milliseconds);

  ExecutionState CurrentKnownState();

  DebuggerExpressionParser::MemoryReader CreateMemoryReader();

 private:
  std::vector<uint32_t> GetActiveBreakpointsInRange(uint32_t address,
                                                    uint32_t length);
  void SuspendBreakpoints(const std::vector<uint32_t>& breakpoints);
  void RestoreBreakpoints(const std::vector<uint32_t>& breakpoints,
                          bool wait = true);

  [[nodiscard]] bool BreakAtStart() const;
  bool SetDebugger(bool enabled);
  bool RestartAndReconnect(uint32_t reboot_flags);

  void OnNotification(const std::shared_ptr<XBDMNotification>&);

  static void OnVX(const std::shared_ptr<NotificationVX>&);
  void OnDebugStr(const std::shared_ptr<NotificationDebugStr>&);
  void OnModuleLoaded(const std::shared_ptr<NotificationModuleLoaded>&);
  void OnSectionLoaded(const std::shared_ptr<NotificationSectionLoaded>&);
  void OnSectionUnloaded(const std::shared_ptr<NotificationSectionUnloaded>&);
  void OnThreadCreated(const std::shared_ptr<NotificationThreadCreated>&);
  void OnThreadTerminated(const std::shared_ptr<NotificationThreadTerminated>&);
  void OnExecutionStateChanged(
      const std::shared_ptr<NotificationExecutionStateChanged>&);
  void OnBreakpoint(const std::shared_ptr<NotificationBreakpoint>&);
  void OnWatchpoint(const std::shared_ptr<NotificationWatchpoint>&);
  void OnSingleStep(const std::shared_ptr<NotificationSingleStep>&);
  void OnException(const std::shared_ptr<NotificationException>&);

  /**
   * Called by the various On<x> handlers for breakpoints/watches/steps/fce's
   */
  void PerformAfterStopActions(const std::shared_ptr<Thread>& active_thread);

  bool BreakOnNextThreadCreate();

  //! Resumes execution so that a halt requested while execution was stopped
  //! takes effect, then waits for a halted thread and makes it active.
  bool ResumeToApplyHalt(uint32_t max_wait_milliseconds);

  //! If the target has stopped without a thread-specific notification having
  //! set the active thread, polls the known threads to find a stopped one.
  void ResolveActiveThreadIfNeeded();

  //! Waits up to the given time for the active thread to be resolved after a
  //! stop (e.g., by a break notification). Returns true if it was resolved.
  bool WaitForActiveThreadResolution(uint32_t max_wait_milliseconds);

  //! Returns the number of "execution stopped" notifications processed so far.
  uint32_t StopCount();

  //! Waits up to the given time for a stop after `stop_count` stops had been
  //! processed, and for that stop's active thread to be resolved (e.g., by a
  //! break notification). Returns true if both happened.
  bool WaitForActiveThreadAfterStop(uint32_t stop_count,
                                    uint32_t max_wait_milliseconds);

 private:
  bool is_attached_{false};
  std::shared_ptr<XBDMContext> context_;

  mutable std::mutex state_lock_;
  std::condition_variable state_condition_variable_;
  ExecutionState state_{S_INVALID};

  std::optional<uint32_t> active_thread_id_;
  //! Set when the target has stopped but the active thread has not yet been
  //! determined. Guarded by threads_lock_.
  bool active_thread_unresolved_{false};
  //! Incremented whenever the active thread or its resolution state changes.
  //! Guarded by threads_lock_.
  uint32_t active_thread_generation_{0};
  //! Number of "execution stopped" notifications processed. Guarded by
  //! threads_lock_.
  uint32_t stop_count_{0};

  mutable std::recursive_mutex threads_lock_;
  //! Notified whenever the active thread or its resolution state changes.
  std::condition_variable_any active_thread_condition_variable_;
  std::list<std::shared_ptr<Thread>> threads_;

  mutable std::recursive_mutex modules_lock_;
  //! Map of base virtual address to Module.
  std::map<uint32_t, std::shared_ptr<Module>> modules_;

  mutable std::recursive_mutex sections_lock_;
  //! Map of virtual address to Section
  std::map<uint32_t, std::shared_ptr<Section>> sections_;

  mutable std::recursive_mutex memory_regions_lock_;
  std::list<std::shared_ptr<MemoryRegion>> memory_regions_;

  std::map<int, std::string> debugstr_accumulator_;

  mutable std::recursive_mutex conditions_lock_;
  // Maps <BreakpointType, Address> to strings defining IF conditions.
  std::map<std::pair<BreakpointType, uint32_t>, std::string>
      breakpoint_conditions_;

  mutable std::mutex breakpoints_lock_;
  std::set<uint32_t> breakpoints_;

  bool target_not_debuggable_{false};
  int notification_handler_id_{0};

  bool print_thread_info_on_break_{true};
};

#endif  // XBDM_GDB_BRIDGE_SRC_XBOX_DEBUGGER_DEBUGGER_H_
