#include "xbdm_debugger.h"

#include <capstone/capstone.h>

#include <chrono>

#include "debugger_expression_parser.h"
#include "notification/xbdm_notification.h"
#include "util/logging.h"
#include "util/path.h"
#include "util/timer.h"
#include "xbox/xbdm_context.h"

static constexpr uint32_t kRestartRebootingMaxWaitMilliseconds = 5 * 1000;
static constexpr uint32_t kRestartPendingMaxWaitMilliseconds = 15 * 1000;
static constexpr uint32_t kBreakAtStartMaxWaitMilliseconds = 20 * 1000;
static constexpr uint32_t kPostBreakAtStartThreadCreateMakeWaitMilliseconds =
    5 * 1000;

//! The maximum delta between a known EIP and a call target to consider the call
//! likely to have actually been taken.
static constexpr uint32_t kMaxReasonableFunctionOffset = 1024;

XBDMDebugger::XBDMDebugger(std::shared_ptr<XBDMContext> context)
    : context_(std::move(context)) {}

XBDMDebugger::ScopedResume::ScopedResume(XBDMDebugger& dbg) : debugger(dbg) {
  auto stop_request = std::make_shared<::Stop>();
  debugger.context_->SendCommandSync(stop_request);
  should_resume = stop_request->status == StatusCode::OK;

  if (should_resume) {
    if (!debugger.WaitForState(ExecutionState::S_STOPPED,
                               kDefaultHaltAllMaxWaitMilliseconds)) {
      LOG_DEBUGGER(error) << "ScopedResume: Timed out waiting for stop.";
    }
  }
}

XBDMDebugger::ScopedResume::~ScopedResume() {
  if (should_resume) {
    if (!debugger.Go()) {
      LOG_DEBUGGER(error) << "ScopedResume: Failed to resume execution.";
    }
  }
}

static bool RequestDebugNotifications(uint16_t port,
                                      std::shared_ptr<XBDMContext> context) {
  // Attempt to unregister any previous notifications on the given port.
  {
    auto request = std::make_shared<NotifyAt>(port, true, true);
    context->SendCommandSync(request);
  }

  {
    auto request = std::make_shared<NotifyAt>(port, false, true);
    context->SendCommandSync(request);
    if (!request->IsOK()) {
      LOG_DEBUGGER(error) << "Failed to request notifications "
                          << request->status << " " << request->message;
      return false;
    }
  }

  return true;
}

bool XBDMDebugger::Attach() {
  IPAddress address;
  if (!context_->GetNotificationServerAddress(address)) {
    if (!context_->StartNotificationListener(address)) {
      return false;
    }
    bool is_started = context_->GetNotificationServerAddress(address);
    if (!is_started) {
      assert(!"Failed to start notification server.");
      return false;
    }
  }

  // If a notification handler is currently active, attempt to wait until the
  // target is likely to be responsive before re-registering the notification
  // handler. This avoids a potential race condition where a gdb debugger
  // attaches during launch of an XBE, fails to reattach a notification handler,
  // and waits forever for the target to enter an interactive state.
  if (notification_handler_id_) {
    auto unsafe_states = std::set<ExecutionState>({S_INVALID, S_REBOOTING});
    WaitForStateNotIn(unsafe_states, kAttachSafeStateMaxWaitMilliseconds);
  }

  // Unregistering a handler does not wait for a notification that is already
  // being dispatched to it, which may then outlive this debugger, so the
  // handler must not retain a raw pointer.
  auto weak_this = weak_from_this();
  if (weak_this.expired()) {
    LOG_DEBUGGER(error) << "XBDMDebugger must be owned by a shared_ptr.";
    return false;
  }
  context_->UnregisterNotificationHandler(notification_handler_id_);
  notification_handler_id_ = context_->RegisterNotificationHandler(
      [weak_this](const std::shared_ptr<XBDMNotification>& notification,
                  XBDMContext&) {
        if (auto debugger = weak_this.lock()) {
          debugger->OnNotification(notification);
        }
      });

  if (!RequestDebugNotifications(address.Port(), context_)) {
    context_->UnregisterNotificationHandler(notification_handler_id_);
    return false;
  }

  if (!SetDebugger(true)) {
    context_->UnregisterNotificationHandler(notification_handler_id_);
    return false;
  }

  if (!FetchThreads()) {
    return false;
  }

  if (!FetchModules()) {
    return false;
  }

  if (!FetchMemoryMap()) {
    return false;
  }

  is_attached_ = true;
  return true;
}

void XBDMDebugger::Shutdown() {
  is_attached_ = false;
  SetDebugger(false);
  // TODO: Request a notifyat drop as well.
  context_->UnregisterNotificationHandler(notification_handler_id_);
  notification_handler_id_ = 0;
}

bool XBDMDebugger::DebugXBE(const std::string& path, bool wait_forever,
                            LaunchMode launch_mode) {
  return DebugXBE(path, "", wait_forever, launch_mode);
}

bool XBDMDebugger::BreakOnNextThreadCreate() {
  // Wait until the first application thread is created.
  {
    auto request = std::make_shared<StopOn>(StopOn::kCreateThread |
                                            StopOn::kFirstChanceException);
    context_->SendCommandSync(request);
    if (!request->IsOK()) {
      LOG_DEBUGGER(error) << "Failed to enable StopOn CreateThread "
                          << request->status << " " << request->message;
      return false;
    }
  }

  if (!ContinueAll()) {
    LOG_DEBUGGER(error) << "Failed to ContinueAll waiting on first app thread.";
  }

  if (!Go()) {
    LOG_DEBUGGER(error) << "Failed to Go waiting on first app thread.";
    return false;
  }

  auto remove_break_on_create = [this]() -> bool {
    auto request = std::make_shared<NoStopOn>(NoStopOn::kCreateThread);
    context_->SendCommandSync(request);
    if (!request->IsOK()) {
      LOG_DEBUGGER(error) << "Failed to disable StopOn CreateThread "
                          << request->status << " " << request->message;
      return false;
    }

    return true;
  };

  if (WaitForState(S_STOPPED,
                   kPostBreakAtStartThreadCreateMakeWaitMilliseconds)) {
    if (!remove_break_on_create()) {
      return false;
    }
  } else {
    remove_break_on_create();

    // This indicates that no new threads were created within the timeout.
    // This may be normal operation, particularly for alternatives to the
    // official XDK.
    LOG_DEBUGGER(warning) << "Timed out waiting for app thread creation.";

    // If no threads are known, force a stop in order to determine an active
    // thread and produce a consistent state.
    if (!ActiveThread()) {
      if (!Stop()) {
        LOG_DEBUGGER(warning)
            << "Failed to stop when attempting to determine active thread.";
      }
      if (!FetchThreads()) {
        LOG_DEBUGGER(warning) << "Failed to fetch threads when attempting to "
                                 "determine active thread.";
      }
      if (!Go()) {
        LOG_DEBUGGER(error) << "Failed to Go after determining active thread.";
        return false;
      }
    }
  }

  return true;
}

bool XBDMDebugger::DebugXBE(const std::string& path,
                            const std::string& command_line, bool wait_forever,
                            LaunchMode launch_mode) {
  std::string xbe_dir;
  std::string xbe_name;
  if (!SplitXBEPath(path, xbe_dir, xbe_name)) {
    LOG_DEBUGGER(error) << "Invalid XBE path '" << path << "'";
    return false;
  }

  uint32_t flags = Reboot::kWait | Reboot::kWarm;
  if (wait_forever) {
    flags |= Reboot::kStop;
  }
  if (!RestartAndReconnect(flags)) {
    LOG_DEBUGGER(error) << "Failed to restart.";
    return false;
  }

  {
    auto request =
        std::make_shared<LoadOnBootTitle>(xbe_name, xbe_dir, command_line);
    context_->SendCommandSync(request);
    if (!request->IsOK()) {
      LOG_DEBUGGER(error) << "Failed to set load on boot title "
                          << request->status << " " << request->message;
      return false;
    }
  }

  if (launch_mode == LaunchMode::NORMAL) {
    return Go();
  }

  if (!BreakAtStart()) {
    return false;
  }

  if (!Go()) {
    return false;
  }

  if (!WaitForState(S_STOPPED, kBreakAtStartMaxWaitMilliseconds)) {
    // This indicates that the target has failed to break at start. It may be
    // worthwhile to stop and halt all threads to attempt to recover.
    LOG_DEBUGGER(error) << "Timed out waiting for break at start.";
  }

  if (!FetchThreads()) {
    LOG_DEBUGGER(warning)
        << "Failed to fetch threads while at start breakpoint.";
  }

  if (launch_mode == LaunchMode::BREAK_AT_APPLICATION_START) {
    if (!BreakOnNextThreadCreate()) {
      return false;
    }
  }

  FetchMemoryMap();

  return true;
}

std::list<std::shared_ptr<Thread>> XBDMDebugger::Threads() {
  std::unique_lock lock(threads_lock_);
  return threads_;
}

std::vector<uint32_t> XBDMDebugger::GetThreadIDs() {
  std::unique_lock lock(threads_lock_);
  std::vector<uint32_t> ret;
  if (threads_.empty()) {
    return {};
  }
  ret.reserve(threads_.size());

  if (active_thread_id_) {
    ret.push_back(*active_thread_id_);
  }

  for (auto& thread : threads_) {
    if (active_thread_id_ && thread->thread_id == *active_thread_id_) {
      continue;
    }
    ret.push_back(thread->thread_id);
  }
  return ret;
}

std::optional<uint32_t> XBDMDebugger::ActiveThreadID() {
  auto thread = ActiveThread();
  if (thread) {
    return thread->thread_id;
  }
  return std::nullopt;
}

std::shared_ptr<Thread> XBDMDebugger::ActiveThread() {
  ResolveActiveThreadIfNeeded();

  const std::lock_guard lock(threads_lock_);
  if (!active_thread_id_) {
    return nullptr;
  }
  return GetThread(*active_thread_id_);
}

void XBDMDebugger::ResolveActiveThreadIfNeeded() {
  uint32_t generation;
  {
    const std::lock_guard lock(threads_lock_);
    if (!active_thread_unresolved_) {
      return;
    }
    generation = active_thread_generation_;
  }

  // GetFirstStoppedThread performs synchronous requests to the target and must
  // not be called with threads_lock_ held.
  auto stopped_thread = GetFirstStoppedThread();

  const std::lock_guard lock(threads_lock_);
  if (generation != active_thread_generation_) {
    // The active thread was set explicitly (e.g., by a break notification) or a
    // new stop occurred while the lookup was in flight.
    return;
  }

  // If no stopped thread was found, retain the previous active thread.
  if (stopped_thread) {
    for (auto& thread : threads_) {
      if (thread->thread_id == stopped_thread->thread_id) {
        active_thread_id_ = stopped_thread->thread_id;
        break;
      }
    }
  }
  active_thread_unresolved_ = false;
  ++active_thread_generation_;
  active_thread_condition_variable_.notify_all();
}

uint32_t XBDMDebugger::StopCount() {
  const std::lock_guard lock(threads_lock_);
  return stop_count_;
}

bool XBDMDebugger::WaitForActiveThreadAfterStop(
    uint32_t stop_count, uint32_t max_wait_milliseconds) {
  std::unique_lock lock(threads_lock_);
  return active_thread_condition_variable_.wait_for(
      lock, std::chrono::milliseconds(max_wait_milliseconds),
      [this, stop_count] {
        return stop_count_ != stop_count && !active_thread_unresolved_;
      });
}

bool XBDMDebugger::WaitForActiveThreadResolution(
    uint32_t max_wait_milliseconds) {
  std::unique_lock lock(threads_lock_);
  return active_thread_condition_variable_.wait_for(
      lock, std::chrono::milliseconds(max_wait_milliseconds),
      [this] { return !active_thread_unresolved_; });
}

std::optional<uint32_t> XBDMDebugger::AnyThreadID() {
  const std::lock_guard lock(threads_lock_);
  if (threads_.empty()) {
    return std::nullopt;
  }

  if (active_thread_id_) {
    return active_thread_id_;
  }

  return threads_.front()->thread_id;
}

std::shared_ptr<Thread> XBDMDebugger::GetAnyThread() {
  auto thread_id = AnyThreadID();
  if (!thread_id) {
    return nullptr;
  }
  return GetThread(*thread_id);
}

std::shared_ptr<Thread> XBDMDebugger::GetThread(uint32_t thread_id) {
  std::lock_guard lock(threads_lock_);
  for (auto& thread : threads_) {
    if (thread->thread_id == thread_id) {
      return thread;
    }
  }
  return nullptr;
}

std::shared_ptr<Thread> XBDMDebugger::GetFirstStoppedThread() {
  LOG_DEBUGGER(trace) << "Looking for first stopped thread";
  std::list<std::shared_ptr<Thread>> threads;
  std::optional<uint32_t> active_thread_id;
  {
    const std::lock_guard lock(threads_lock_);
    if (threads_.empty()) {
      LOG_DEBUGGER(trace) << "No known threads";
      return nullptr;
    }
    threads = threads_;
    active_thread_id = active_thread_id_;
  }

  // Prefer the active thread if it's still stopped. Note that this must not
  // call ActiveThread() as that may resolve the active thread via this method.
  std::shared_ptr<Thread> active_thread =
      active_thread_id ? GetThread(*active_thread_id) : nullptr;
  if (active_thread && active_thread->FetchStopReasonSync(*context_) &&
      active_thread->stopped) {
    return active_thread;
  }

  for (auto& thread : threads) {
    if (active_thread_id && thread->thread_id == *active_thread_id) {
      continue;
    }
    if (thread->FetchStopReasonSync(*context_) && thread->stopped) {
      return thread;
    }
  }

  LOG_DEBUGGER(trace) << "No stopped threads";
  return nullptr;
}

bool XBDMDebugger::SetActiveThread(uint32_t thread_id) {
  const std::lock_guard lock(threads_lock_);
  // An explicit assignment supersedes any pending lazy resolution.
  active_thread_unresolved_ = false;
  ++active_thread_generation_;
  active_thread_condition_variable_.notify_all();

  for (auto& thread : threads_) {
    if (thread->thread_id == thread_id) {
      active_thread_id_ = thread_id;
      return true;
    }
  }

  active_thread_id_ = std::nullopt;
  return false;
}

std::map<uint32_t, std::shared_ptr<Module>> XBDMDebugger::Modules() {
  std::lock_guard lock(modules_lock_);
  if (modules_.empty()) {
    FetchModules();
  }
  return modules_;
}

std::map<uint32_t, std::shared_ptr<Section>> XBDMDebugger::Sections() {
  std::lock_guard module_lock(modules_lock_);
  if (sections_.empty()) {
    FetchModules();
  }

  std::lock_guard section_lock(sections_lock_);
  return sections_;
}

std::map<std::pair<uint32_t, uint32_t>, std::shared_ptr<Module>>
XBDMDebugger::ModuleRanges() {
  auto modules = Modules();

  std::map<std::pair<uint32_t, uint32_t>, std::shared_ptr<Module>> ret;
  for (const auto& entry : modules) {
    ret.emplace(entry.second->MemoryRange(), entry.second);
  }

  return ret;
}

void XBDMDebugger::OnNotification(
    const std::shared_ptr<XBDMNotification>& notification) {
  if (notification->Type() == NT_CUSTOM) {
    return;
  }

  LOG_DEBUGGER(trace) << "Notification received " << *notification;
  switch (notification->Type()) {
    case NT_VX:
      OnVX(std::dynamic_pointer_cast<NotificationVX>(notification));
      break;

    case NT_DEBUGSTR:
      OnDebugStr(std::dynamic_pointer_cast<NotificationDebugStr>(notification));
      break;

    case NT_MODULE_LOADED:
      OnModuleLoaded(
          std::dynamic_pointer_cast<NotificationModuleLoaded>(notification));
      break;

    case NT_SECTION_LOADED:
      OnSectionLoaded(
          std::dynamic_pointer_cast<NotificationSectionLoaded>(notification));
      break;

    case NT_SECTION_UNLOADED:
      OnSectionUnloaded(
          std::dynamic_pointer_cast<NotificationSectionUnloaded>(notification));
      break;

    case NT_THREAD_CREATED:
      OnThreadCreated(
          std::dynamic_pointer_cast<NotificationThreadCreated>(notification));
      break;

    case NT_THREAD_TERMINATED:
      OnThreadTerminated(
          std::dynamic_pointer_cast<NotificationThreadTerminated>(
              notification));
      break;

    case NT_EXECUTION_STATE_CHANGED:
      OnExecutionStateChanged(
          std::dynamic_pointer_cast<NotificationExecutionStateChanged>(
              notification));
      break;

    case NT_BREAKPOINT:
      OnBreakpoint(
          std::dynamic_pointer_cast<NotificationBreakpoint>(notification));
      break;

    case NT_WATCHPOINT:
      OnWatchpoint(
          std::dynamic_pointer_cast<NotificationWatchpoint>(notification));
      break;

    case NT_SINGLE_STEP:
      OnSingleStep(
          std::dynamic_pointer_cast<NotificationSingleStep>(notification));
      break;

    case NT_EXCEPTION:
      OnException(
          std::dynamic_pointer_cast<NotificationException>(notification));
      break;

    case NT_INVALID:
      LOG_DEBUGGER(error) << "XBDMNotif: Received invalid notification type.";
      break;

    case NT_CUSTOM:
      // Custom events are not interesting to the debugger.
      break;
  }
}

void XBDMDebugger::OnVX(const std::shared_ptr<NotificationVX>& msg) {
  LOG_DEBUGGER(info) << "XBDMNotif: VX notification: " << std::endl << *msg;
}

void XBDMDebugger::OnDebugStr(
    const std::shared_ptr<NotificationDebugStr>& msg) {
  if (!msg->is_terminated) {
    auto existing = debugstr_accumulator_.find(msg->thread_id);
    if (existing != debugstr_accumulator_.end()) {
      debugstr_accumulator_[msg->thread_id] += msg->text;
    } else {
      debugstr_accumulator_[msg->thread_id] = msg->text;
    }
    return;
  }

  auto existing = debugstr_accumulator_.find(msg->thread_id);
  if (existing != debugstr_accumulator_.end()) {
    LOG_DEBUGGER(info) << std::endl << existing->second << *msg;
    debugstr_accumulator_.erase(existing);
    return;
  }

  LOG_DEBUGGER(info) << std::endl << *msg;
}

void XBDMDebugger::OnModuleLoaded(
    const std::shared_ptr<NotificationModuleLoaded>& msg) {
  LOG_DEBUGGER(info) << "Module loaded";
  std::unique_lock lock(modules_lock_);
  auto mod = std::make_shared<Module>(msg->module);
  modules_[mod->base_address] = mod;
  FetchMemoryMap();
}

void XBDMDebugger::OnSectionLoaded(
    const std::shared_ptr<NotificationSectionLoaded>& msg) {
  std::unique_lock lock(sections_lock_);
  auto section = std::make_shared<Section>(msg->section);
  sections_[section->base_address] = section;
  FetchMemoryMap();
}

void XBDMDebugger::OnSectionUnloaded(
    const std::shared_ptr<NotificationSectionUnloaded>& msg) {
  std::unique_lock lock(sections_lock_);
  auto& section = msg->section;
  sections_.erase(section.base_address);
  FetchMemoryMap();
}

void XBDMDebugger::OnThreadCreated(
    const std::shared_ptr<NotificationThreadCreated>& msg) {
  LOG_DEBUGGER(info) << "Thread created: " << msg->thread_id;
  const std::lock_guard lock(threads_lock_);
  for (auto& thread : threads_) {
    if (thread->thread_id == msg->thread_id) {
      LOG_DEBUGGER(warning)
          << "Ignoring duplicate thread creation for " << msg->thread_id;
      return;
    }
  }

  threads_.push_back(std::make_shared<Thread>(msg->thread_id));
}

void XBDMDebugger::OnThreadTerminated(
    const std::shared_ptr<NotificationThreadTerminated>& msg) {
  LOG_DEBUGGER(info) << "Thread terminated: " << msg->thread_id;
  const std::lock_guard lock(threads_lock_);
  for (auto it = threads_.begin(); it != threads_.end(); ++it) {
    auto& thread = *it;
    if (thread->thread_id == msg->thread_id) {
      if (active_thread_id_ && thread->thread_id == *active_thread_id_) {
        active_thread_id_ = std::nullopt;
      }
      threads_.erase(it);
      return;
    }
  }

  LOG_DEBUGGER(warning)
      << "XBDMNotif: Received thread termination message for unknown thread "
      << msg->thread_id;
}

void XBDMDebugger::OnExecutionStateChanged(
    const std::shared_ptr<NotificationExecutionStateChanged>& msg) {
  LOG_DEBUGGER(info) << "XBDMNotif: State changed: " << *msg;

  {
    // Determining the stopped thread requires polling every known thread. In
    // the common case a thread-specific notification (break, watchpoint, etc.)
    // will immediately follow the state change and set the active thread
    // directly, so the lookup is deferred until something actually needs the
    // active thread (see ResolveActiveThreadIfNeeded).
    //
    // This is done before publishing the new state so that a waiter (e.g.,
    // HaltAll) that explicitly sets the active thread is not overridden.
    const std::lock_guard lock(threads_lock_);
    active_thread_unresolved_ = msg->state == ExecutionState::S_STOPPED;
    if (active_thread_unresolved_) {
      ++stop_count_;
    }
    ++active_thread_generation_;
    active_thread_condition_variable_.notify_all();
  }

  {
    const std::lock_guard lock(state_lock_);
    state_ = msg->state;
    if (state_ == ExecutionState::S_REBOOTING) {
      modules_.clear();
      sections_.clear();
      std::lock_guard lock(breakpoints_lock_);
      breakpoints_.clear();
    }
  }
  if (msg->state == ExecutionState::S_STOPPED) {
    std::vector<uint32_t> breakpoints_to_restore;
    {
      std::lock_guard lock(breakpoints_lock_);
      breakpoints_to_restore.assign(breakpoints_.begin(), breakpoints_.end());
    }
    if (!breakpoints_to_restore.empty()) {
      RestoreBreakpoints(breakpoints_to_restore, false);
    }

    FetchMemoryMap();
  }
  state_condition_variable_.notify_all();
}

void XBDMDebugger::OnBreakpoint(
    const std::shared_ptr<NotificationBreakpoint>& msg) {
  auto thread = GetThread(msg->thread_id);
  if (!thread) {
    LOG_DEBUGGER(warning)
        << "XBDMNotif: Received breakpoint message for unknown thread "
        << msg->thread_id;
    return;
  }

  thread->last_known_address = msg->address;
  // TODO: Set the stop reason from the notification content.
  thread->FetchStopReasonSync(*context_);
  // The stop reason is fetched before the thread is made active so that
  // waiters (e.g., HaltAll) observe its current stop state.
  SetActiveThread(thread->thread_id);

  // Threads created with StopOn CreateThread will be started in a suspended
  // state and should be resumed here.
  thread->FetchInfoSync(*context_);
  if (thread->suspend_count > 0) {
    thread->Resume(*context_);
  }

  auto condition =
      FindBreakpointCondition(BreakpointType::BREAKPOINT, msg->address);

  if (condition) {
    thread->FetchContextSync(*context_);
    if (thread->context.has_value()) {
      DebuggerExpressionParser parser(*thread->context, thread->thread_id,
                                      CreateMemoryReader());
      auto result = parser.Parse(*condition);
      if (result.has_value()) {
        if (*result == 0) {
          LOG_DEBUGGER(info)
              << "Condition '" << *condition << "' false, continuing.";
          ContinueThread(thread->thread_id);
          if (!Go()) {
            LOG_DEBUGGER(warning) << "Failed to go after ignored breakpoint";
          }
          return;
        }
      } else {
        LOG_DEBUGGER(warning) << "Failed to parse condition '" << *condition
                              << "': '" << result.error() << "'";
      }
    }
  }

  PerformAfterStopActions(thread);
}

void XBDMDebugger::OnWatchpoint(
    const std::shared_ptr<NotificationWatchpoint>& msg) {
  LOG_DEBUGGER(trace) << "Watchpoint " << msg->thread_id << "@" << std::hex
                      << msg->address << " accessing " << msg->watched_address
                      << std::dec;

  auto thread = GetThread(msg->thread_id);
  if (!thread) {
    LOG_DEBUGGER(warning)
        << "XBDMNotif: Received breakpoint message for unknown thread "
        << msg->thread_id;
    return;
  }

  thread->last_known_address = msg->address;
  // TODO: Set the stop reason from the notification content.
  thread->FetchStopReasonSync(*context_);
  // The stop reason is fetched before the thread is made active so that
  // waiters (e.g., HaltAll) observe its current stop state.
  SetActiveThread(thread->thread_id);

  std::optional<BreakpointType> breakpoint_type;
  switch (msg->type) {
    case NotificationWatchpoint::AT_READ:
      breakpoint_type = BreakpointType::READ_WATCH;
      break;

    case NotificationWatchpoint::AT_WRITE:
      breakpoint_type = BreakpointType::WRITE_WATCH;
      break;

    case NotificationWatchpoint::AT_EXECUTE:
      breakpoint_type = BreakpointType::EXECUTE_WATCH;
      break;

    default:
      LOG_DEBUGGER(warning)
          << "Watchpoint notification received with invalid access type";
      break;
  }

  if (breakpoint_type) {
    auto condition =
        FindBreakpointCondition(*breakpoint_type, msg->watched_address);
    if (condition) {
      thread->FetchContextSync(*context_);
      if (thread->context.has_value()) {
        DebuggerExpressionParser parser(*thread->context, thread->thread_id,
                                        CreateMemoryReader());
        auto result = parser.Parse(*condition);
        if (result.has_value()) {
          if (*result == 0) {
            LOG_DEBUGGER(info)
                << "Condition '" << *condition << "' false, continuing.";
            ContinueThread(thread->thread_id);
            if (!Go()) {
              LOG_DEBUGGER(warning) << "Failed to go after ignored breakpoint";
            }
            return;
          }
        } else {
          LOG_DEBUGGER(warning) << "Failed to parse condition '" << *condition
                                << "': '" << result.error() << "'";
        }
      }
    }
  }

  PerformAfterStopActions(thread);
}

void XBDMDebugger::OnSingleStep(
    const std::shared_ptr<NotificationSingleStep>& msg) {
  auto thread = GetThread(msg->thread_id);
  if (!thread) {
    LOG_DEBUGGER(warning)
        << "XBDMNotif: Received breakpoint message for unknown thread "
        << msg->thread_id;
    return;
  }

  thread->last_known_address = msg->address;
  // TODO: Set the stop reason from the notification content.
  thread->FetchStopReasonSync(*context_);
  // The stop reason is fetched before the thread is made active so that
  // waiters (e.g., HaltAll) observe its current stop state.
  SetActiveThread(thread->thread_id);

  PerformAfterStopActions(thread);
}

void XBDMDebugger::OnException(
    const std::shared_ptr<NotificationException>& msg) {
  LOG_DEBUGGER(warning) << "Received exception: " << *msg;
  auto thread = GetThread(msg->thread_id);
  if (!thread) {
    LOG_DEBUGGER(warning)
        << "XBDMNotif: Received breakpoint message for unknown thread "
        << msg->thread_id;
    return;
  }

  thread->last_known_address = msg->address;
  // TODO: Set the stop reason from the notification content.
  thread->FetchStopReasonSync(*context_);
  // The stop reason is fetched before the thread is made active so that
  // waiters (e.g., HaltAll) observe its current stop state.
  SetActiveThread(thread->thread_id);

  PerformAfterStopActions(thread);
}

void XBDMDebugger::PerformAfterStopActions(
    const std::shared_ptr<Thread>& active_thread) {
  if (print_thread_info_on_break_) {
    std::stringstream context_info;

    if (active_thread->FetchContextSync(*context_)) {
      context_info << *active_thread->context;
    } else {
      context_info << "[Failed to fetch active thread context]";
    }

    LOG_DEBUGGER(info) << "Active thread:" << std::endl
                       << *active_thread << context_info.str();
  }
}

std::vector<XBDMDebugger::BacktraceFrame> XBDMDebugger::GuessBackTrace(
    uint32_t thread_id) {
  ScopedResume resume_guard(*this);

  auto thread = GetThread(thread_id);
  if (!thread) {
    LOG_DEBUGGER(error) << "GuessBackTrace: Thread " << thread_id
                        << " not found.";
    return {};
  }

  if (!thread->FetchContextSync(*context_)) {
    LOG_DEBUGGER(error) << "GuessBackTrace: Failed to fetch context for thread "
                        << thread_id;
    return {};
  }

  if (!thread->FetchInfoSync(*context_)) {
    LOG_DEBUGGER(error) << "GuessBackTrace: Failed to fetch info for thread "
                        << thread_id;
    return {};
  }

  if (!thread->base.has_value() || !thread->limit.has_value()) {
    LOG_DEBUGGER(error) << "GuessBackTrace: Stack limits unknown for thread "
                        << thread_id;
    return {};
  }

  uint32_t esp = thread->context->esp.value_or(0);
  uint32_t stack_base = *thread->base;
  uint32_t stack_limit = *thread->limit;

  if (esp < stack_limit || esp >= stack_base) {
    LOG_DEBUGGER(warning) << "GuessBackTrace: ESP " << std::hex << esp
                          << " outside stack range [" << stack_limit << ", "
                          << stack_base << ")";
  }

  uint32_t confirmed_eip = thread->context->eip.value_or(0);
  std::optional<uint32_t> speculative_eip;
  bool speculative_is_strong = false;

  struct PendingFrame {
    BacktraceFrame frame;
    uint32_t call_site;
  };
  std::vector<PendingFrame> pending_frames;

  std::vector<BacktraceFrame> guessed_frames;
  uint32_t current_sp = esp;
  uint32_t bytes_scanned = 0;
  static constexpr uint32_t kMaxScanBytes = 1024;
  static constexpr size_t kMaxFrames = 16;
  static constexpr uint32_t kInstructionLookbehind = 16;

  csh handle;
  if (cs_open(CS_ARCH_X86, CS_MODE_32, &handle) != CS_ERR_OK) {
    LOG_DEBUGGER(error) << "GuessBackTrace: Failed to initialize Capstone";
    return {};
  }
  cs_option(handle, CS_OPT_DETAIL, CS_OPT_ON);

  std::shared_ptr<void> cs_cleanup(nullptr, [&](void*) { cs_close(&handle); });
  auto sections = Sections();

  uint32_t next_chain_id = 1;
  auto flush_pending = [&](bool as_suspicious) {
    if (pending_frames.empty()) {
      return;
    }

    uint32_t id = 0;
    if (as_suspicious) {
      id = next_chain_id++;
    }

    for (auto& item : pending_frames) {
      item.frame.chain_id = id;
      if (as_suspicious) {
        item.frame.is_suspicious = true;
      }
      guessed_frames.push_back(item.frame);
    }
    pending_frames.clear();
  };

  while (bytes_scanned < kMaxScanBytes &&
         (guessed_frames.size() + pending_frames.size()) < kMaxFrames &&
         current_sp < stack_base) {
    auto maybe_val = GetDWORD(current_sp);
    if (!maybe_val) {
      current_sp += 4;
      bytes_scanned += 4;
      continue;
    }
    uint32_t val = *maybe_val;

    bool in_executable_section = false;
    auto it = sections.upper_bound(val);
    if (it != sections.begin()) {
      --it;
      const auto& section = it->second;
      if (val >= section->base_address &&
          val < section->base_address + section->size) {
        if (section->name == ".text" || section->name == "KDCODE") {
          in_executable_section = true;
        }
      }
    }

    if (in_executable_section) {
      uint32_t read_addr = val - kInstructionLookbehind;
      auto bytes = GetMemory(read_addr, kInstructionLookbehind);
      if (bytes && bytes->size() == kInstructionLookbehind) {
        cs_insn* insn;
        size_t count = cs_disasm(handle, bytes->data(), bytes->size(),
                                 read_addr, 0, &insn);
        if (count > 0) {
          const auto& last_insn = insn[count - 1];
          // Ensure the instruction ends exactly at the return address.
          if (last_insn.address + last_insn.size == val &&
              last_insn.id == X86_INS_CALL) {
            bool match_confirmed = false;
            bool match_speculative = false;
            uint32_t target_addr = 0;
            bool is_immediate = false;

            if (last_insn.detail && last_insn.detail->x86.op_count > 0) {
              const auto& op = last_insn.detail->x86.operands[0];
              if (op.type == X86_OP_IMM) {
                target_addr = static_cast<uint32_t>(op.imm);
                is_immediate = true;

                // Helper to check range match.
                auto is_match = [&](uint32_t anchor) {
                  return target_addr <= anchor &&
                         (anchor - target_addr <= kMaxReasonableFunctionOffset);
                };

                if (is_match(confirmed_eip)) {
                  match_confirmed = true;
                } else if (speculative_eip && is_match(*speculative_eip)) {
                  match_speculative = true;
                }
              }
            }

            if (match_confirmed) {
              // Any pending speculative frames are likely spurious.
              flush_pending(true);

              guessed_frames.push_back({val, false, target_addr, false, 0});
              confirmed_eip = last_insn.address;
              speculative_eip = std::nullopt;
              speculative_is_strong = false;
            } else if (match_speculative) {
              pending_frames.push_back(
                  {{val, false, target_addr, false},
                   static_cast<uint32_t>(last_insn.address)});
              speculative_eip = last_insn.address;
            } else {
              flush_pending(!speculative_is_strong);

              if (is_immediate) {
                pending_frames.push_back(
                    {{val, false, target_addr, true},
                     static_cast<uint32_t>(last_insn.address)});
                speculative_eip = last_insn.address;
                speculative_is_strong = false;
              } else {
                pending_frames.push_back(
                    {{val, true, std::nullopt, false},
                     static_cast<uint32_t>(last_insn.address)});
                speculative_eip = last_insn.address;
                speculative_is_strong = true;
              }
            }
          }
          cs_free(insn, count);
        }
      }
    }

    current_sp += 4;
    bytes_scanned += 4;
  }

  flush_pending(!speculative_is_strong);

  return guessed_frames;
}

bool XBDMDebugger::RestartAndAttach(int flags) {
  if (!RestartAndReconnect(flags)) {
    return false;
  }
  if (!BreakAtStart()) {
    return false;
  }

  return Go();
}

bool XBDMDebugger::Stop() const {
  auto request = std::make_shared<::Stop>();
  context_->SendCommandSync(request);
  if (!request->IsOK()) {
    LOG_DEBUGGER(error) << "'stop' failed: " << request->status << " "
                        << request->message;
    return false;
  }
  return true;
}

bool XBDMDebugger::Go() const {
  auto request = std::make_shared<::Go>();
  context_->SendCommandSync(request);
  if (!request->IsOK()) {
    LOG_DEBUGGER(error) << "'go' failed: " << request->status << " "
                        << request->message;
    return false;
  }
  return true;
}

bool XBDMDebugger::BreakAtStart() const {
  auto request = std::make_shared<::BreakAtStart>();
  context_->SendCommandSync(request);
  if (!request->IsOK()) {
    LOG_DEBUGGER(error) << "Failed to request break at start "
                        << request->status << " " << request->message;
    return false;
  }
  return true;
}

bool XBDMDebugger::SetDebugger(bool enabled) {
  auto request = std::make_shared<Debugger>();
  context_->SendCommandSync(request);
  if (!request->IsOK()) {
    LOG_DEBUGGER(error) << "Failed to enable debugger " << request->status
                        << " " << request->message;
    return false;
  }
  target_not_debuggable_ = !request->debuggable;
  return true;
}

bool XBDMDebugger::FetchThreads() {
  auto request = std::make_shared<::Threads>();
  context_->SendCommandSync(request);
  if (!request->IsOK()) {
    LOG_DEBUGGER(error) << "Failed to fetch thread list " << request->status
                        << " " << request->message;
    return false;
  }

  const std::lock_guard lock(threads_lock_);
  threads_.clear();
  for (auto thread_id : request->threads) {
    threads_.emplace_back(std::make_shared<Thread>(thread_id));
  }

  auto& context = *context_;
  for (auto& thread : threads_) {
    if (!thread->FetchInfoSync(context)) {
      LOG_DEBUGGER(error) << "Failed to fetch info for thread "
                          << thread->thread_id;
    }
  }

  return true;
}

bool XBDMDebugger::FetchModules() {
  auto request = std::make_shared<::Modules>();
  context_->SendCommandSync(request);
  if (!request->IsOK()) {
    LOG_DEBUGGER(error) << "Failed to fetch module list " << request->status
                        << " " << request->message;
    return false;
  }

  const std::lock_guard lock(modules_lock_);
  modules_.clear();
  {
    const std::lock_guard sections_lock(sections_lock_);
    sections_.clear();
  }
  for (auto& module : request->modules) {
    modules_[module.base_address] = std::make_shared<Module>(module);
    FetchSections(module.name);
  }

  return true;
}

bool XBDMDebugger::FetchSections(const std::string& module_name) {
  auto request = std::make_shared<ModSections>(module_name);
  context_->SendCommandSync(request);
  if (!request->IsOK()) {
    LOG_DEBUGGER(error) << "Failed to fetch sections for module '"
                        << module_name << "' " << request->status << " "
                        << request->message;
    return false;
  }

  const std::lock_guard lock(sections_lock_);
  for (auto& section : request->sections) {
    sections_[section.base] = std::make_shared<Section>(
        section.name, section.base, section.size, section.index, section.flags);
  }

  return true;
}

bool XBDMDebugger::FetchMemoryMap() {
  auto request = std::make_shared<::WalkMem>();
  context_->SendCommandSync(request);
  if (!request->IsOK()) {
    LOG_DEBUGGER(error) << "Failed to fetch memory map " << request->status
                        << " " << request->message;
    return false;
  }

  const std::lock_guard lock(memory_regions_lock_);
  memory_regions_.clear();
  for (auto& region : request->regions) {
    memory_regions_.emplace_back(std::make_shared<MemoryRegion>(region));
  }
  memory_regions_.sort([](const std::shared_ptr<MemoryRegion>& a,
                          const std::shared_ptr<MemoryRegion>& b) {
    return a->start < b->start;
  });

  return true;
}

bool XBDMDebugger::RestartAndReconnect(uint32_t reboot_flags) {
  assert(context_);
  LOG_DEBUGGER(trace) << "Rebooting remote with flags " << std::setw(8)
                      << std::hex << reboot_flags;
  {
    auto request = std::make_shared<::Reboot>(reboot_flags);
    context_->SendCommandSync(request);
    if (!request->IsOK()) {
      LOG_DEBUGGER(error) << "'reboot' failed: " << request->status << " "
                          << request->message;
      return false;
    }
  }

  // Wait for the Xbox to indicate that it is about to reboot.
  LOG_DEBUGGER(trace) << "Awaiting rebooting notification.";
  if (!WaitForState(S_REBOOTING, kRestartRebootingMaxWaitMilliseconds)) {
    LOG_DEBUGGER(warning) << "Timed out waiting for rebooting message.";
  }

  // Drop all active connections; the Xbox will re-establish the notification
  // channel after it finishes rebooting.
  context_->CloseActiveConnections();

  // Then wait for the notification connection to be reestablished. A real
  // devkit interaction waits for a pending notification before reconnecting the
  // 731 transport, but the bridge fetches module information on the modload
  // notifications that come in before pending. To avoid having to delay these
  // fetches, the notification channel reconnect triggers the transport level
  // reconnect.

  LOG_DEBUGGER(trace) << "Awaiting pending notification.";
  if (!WaitForStateIn({S_PENDING, S_STARTED},
                      kRestartPendingMaxWaitMilliseconds)) {
    LOG_DEBUGGER(warning) << "Timed out waiting for pending message.";
    return false;
  }

  return SetDebugger(true);
}

bool XBDMDebugger::WaitForState(ExecutionState s,
                                uint32_t max_wait_milliseconds) {
  std::unique_lock lock(state_lock_);
  return state_condition_variable_.wait_for(
      lock, std::chrono::milliseconds(max_wait_milliseconds),
      [this, s] { return state_ == s; });
}

bool XBDMDebugger::WaitForStateIn(const std::set<ExecutionState>& target_states,
                                  uint32_t max_wait_milliseconds) {
  std::unique_lock lock(state_lock_);
  return state_condition_variable_.wait_for(
      lock, std::chrono::milliseconds(max_wait_milliseconds),
      [this, &target_states] {
        return target_states.find(state_) != target_states.end();
      });
}

bool XBDMDebugger::WaitForStateNotIn(
    const std::set<ExecutionState>& banned_states,
    uint32_t max_wait_milliseconds) {
  std::unique_lock lock(state_lock_);
  return state_condition_variable_.wait_for(
      lock, std::chrono::milliseconds(max_wait_milliseconds),
      [this, &banned_states] {
        return banned_states.find(state_) == banned_states.end();
      });
}

ExecutionState XBDMDebugger::CurrentKnownState() {
  std::unique_lock lock(state_lock_);
  return state_;
}

bool XBDMDebugger::StepInstruction(bool resume) {
  auto thread = ActiveThread();
  if (!thread) {
    LOG_DEBUGGER(error) << "StepInstruction called with no active thread.";
    return false;
  }

  if (!Stop()) {
    return false;
  }

  if (!thread->FetchContextSync(*context_)) {
    LOG_DEBUGGER(error) << "Failed to fetch context for active thread.";
    return false;
  }
  if (!thread->context->eip.has_value()) {
    LOG_DEBUGGER(error) << "Active thread context has no EIP.";
    return false;
  }
  uint32_t eip = thread->context->eip.value();
  auto breakpoints = GetActiveBreakpointsInRange(eip, 1);

  struct ScopedBreakpointSuspender {
    XBDMDebugger& debugger;
    const std::vector<uint32_t>& breakpoints;
    bool dismissed = false;

    ScopedBreakpointSuspender(XBDMDebugger& d, const std::vector<uint32_t>& bps)
        : debugger(d), breakpoints(bps) {
      if (!breakpoints.empty()) {
        debugger.SuspendBreakpoints(breakpoints);
      }
    }

    ~ScopedBreakpointSuspender() {
      if (!dismissed && !breakpoints.empty()) {
        debugger.RestoreBreakpoints(breakpoints);
      }
    }

    void Dismiss() { dismissed = true; }
  } suspender(*this, breakpoints);

  if (!thread->StepInstruction(*context_)) {
    return false;
  }

  if (resume && !Go()) {
    return false;
  }

  suspender.Dismiss();
  return true;
}

bool XBDMDebugger::StepFunction() {
  auto thread_id = ActiveThreadID();
  if (!thread_id) {
    return false;
  }

  if (!Stop()) {
    return false;
  }

  bool ret = true;
  auto request = std::make_shared<::FuncCall>(*thread_id);
  context_->SendCommandSync(request);
  ret = request->IsOK();
  return Go() && ret;
}

bool XBDMDebugger::ContinueAll(bool no_break_on_exception) {
  std::list<std::shared_ptr<Thread>> threads = Threads();
  bool ret = true;
  for (auto& thread : threads) {
    if (!thread->Continue(*context_, no_break_on_exception)) {
      LOG_DEBUGGER(error) << "Failed to continue thread " << thread->thread_id;
      ret = false;
    }
  }
  return ret;
}

bool XBDMDebugger::ContinueThread(uint32_t thread_id,
                                  bool no_break_on_exception) {
  auto thread = GetThread(thread_id);
  if (!thread) {
    LOG_DEBUGGER(error) << "Failed to continue unknown thread " << thread_id;
    return false;
  }

  if (!thread->Continue(*context_, no_break_on_exception)) {
    LOG_DEBUGGER(error) << "Failed to continue thread " << thread->thread_id;
    return false;
  }
  return true;
}

bool XBDMDebugger::HaltAll(uint32_t optimistic_max_wait) {
  std::list<std::shared_ptr<Thread>> threads = Threads();
  if (threads.empty()) {
    LOG_DEBUGGER(warning) << "HaltAll called with no threads.";
    return true;
  }

  // XBDM defers a "halt" requested while execution is stopped until execution
  // next resumes, at which point it would produce a break that nobody asked
  // for. If a thread is already halted there is nothing to do.
  const bool was_stopped = CurrentKnownState() == S_STOPPED;
  if (was_stopped) {
    if (auto stopped_thread = GetFirstStoppedThread()) {
      SetActiveThread(stopped_thread->thread_id);
      return true;
    }
  }

  {
    auto request = std::make_shared<::Halt>();
    context_->SendCommandSync(request);
    if (!request->IsOK()) {
      LOG_DEBUGGER(error) << "Failed to request halt " << request->status << " "
                          << request->message;
      return false;
    }
  }

  if (!WaitForState(S_STOPPED, optimistic_max_wait)) {
    LOG_DEBUGGER(error) << "Failed to reach 'stopped' state. Current state is "
                        << state_;
    return false;
  }

  // Halting a running target produces an "execution stopped" notification
  // followed by a "break" notification for the halted thread, which sets the
  // active thread. Wait briefly for it rather than polling every thread.
  std::shared_ptr<Thread> active_thread;
  if (!was_stopped && WaitForActiveThreadResolution(
                          kHaltAllThreadNotificationGracePeriodMilliseconds)) {
    active_thread = ActiveThread();
  }

  if (!active_thread) {
    active_thread = GetFirstStoppedThread();
  }
  if (!active_thread) {
    LOG_DEBUGGER(warning) << "No threads stopped after HaltAll";
    active_thread = threads.front();
  }
  SetActiveThread(active_thread->thread_id);

  // TODO: Verify that this state is possible.
  // If the active_thread is not stopped, poll until it stops.
  // It is likely that this case can never happen in practice, as the execution
  // state is already guaranteed to be S_STOPPED at this point.
  constexpr uint32_t kDelayPerLoopMilliseconds = 10;
  while (!active_thread->stopped && optimistic_max_wait) {
    WaitMilliseconds(kDelayPerLoopMilliseconds);
    LOG_DEBUGGER(trace) << "Polling for thread stop state...";
    active_thread->FetchStopReasonSync(*context_);

    if (kDelayPerLoopMilliseconds > optimistic_max_wait) {
      break;
    }
    optimistic_max_wait -= kDelayPerLoopMilliseconds;
  }
  if (!active_thread->stopped) {
    LOG_DEBUGGER(warning) << "No threads stopped after HaltAll";
  }

  return active_thread->stopped;
}

bool XBDMDebugger::HaltAllResumingIfNeeded(uint32_t optimistic_max_wait) {
  // Execution may have been stopped without stopping any thread (e.g., by an
  // explicit "stop" command). XBDM defers a halt requested in this state until
  // execution next resumes.
  if (CurrentKnownState() != S_STOPPED) {
    return HaltAll(optimistic_max_wait);
  }
  if (auto stopped_thread = GetFirstStoppedThread()) {
    SetActiveThread(stopped_thread->thread_id);
    return true;
  }

  if (Threads().empty()) {
    LOG_DEBUGGER(warning) << "HaltAllResumingIfNeeded called with no threads.";
    return false;
  }

  auto request = std::make_shared<::Halt>();
  context_->SendCommandSync(request);
  if (!request->IsOK()) {
    LOG_DEBUGGER(error) << "Failed to request halt " << request->status << " "
                        << request->message;
    return false;
  }

  return ResumeToApplyHalt(optimistic_max_wait);
}

bool XBDMDebugger::ResumeToApplyHalt(uint32_t max_wait_milliseconds) {
  LOG_DEBUGGER(trace) << "Resuming to apply deferred halt";
  auto stops_before_resume = StopCount();
  if (!Go()) {
    LOG_DEBUGGER(error) << "Failed to resume to apply deferred halt";
    return false;
  }

  // Resuming applies the halt, which produces "execution started", "execution
  // stopped" and then a "break" notification that sets the active thread.
  // Waiting for those notifications rather than polling avoids interrogating
  // every thread, and ensures that they have been processed before the caller
  // reports the stop (so they cannot be mistaken for a later stop).
  if (WaitForActiveThreadAfterStop(
          stops_before_resume,
          kHaltAllThreadNotificationGracePeriodMilliseconds)) {
    auto active_thread = ActiveThread();
    if (active_thread && active_thread->stopped) {
      return true;
    }
  }

  LOG_DEBUGGER(trace) << "No break notification after deferred halt, polling";
  constexpr uint32_t kDelayPerLoopMilliseconds = 10;
  uint32_t waited = 0;
  auto stopped_thread = GetFirstStoppedThread();
  while (!stopped_thread && waited < max_wait_milliseconds) {
    WaitMilliseconds(kDelayPerLoopMilliseconds);
    waited += kDelayPerLoopMilliseconds;
    stopped_thread = GetFirstStoppedThread();
  }

  if (!stopped_thread) {
    LOG_DEBUGGER(warning) << "No threads stopped after deferred halt";
    return false;
  }

  SetActiveThread(stopped_thread->thread_id);
  return true;
}

bool XBDMDebugger::Halt() {
  auto thread = ActiveThread();
  if (!thread) {
    return false;
  }

  return thread->Halt(*context_);
}

DebuggerExpressionParser::MemoryReader XBDMDebugger::CreateMemoryReader() {
  return [this](uint32_t address, uint32_t size)
             -> std::expected<std::vector<uint8_t>, std::string> {
    auto mem = GetMemory(address, size);
    if (!mem.has_value()) {
      return std::unexpected("Failed to read memory at " +
                             std::to_string(address));
    }
    return mem.value();
  };
}

std::vector<uint32_t> XBDMDebugger::GetActiveBreakpointsInRange(
    uint32_t address, uint32_t length) {
  std::vector<uint32_t> overlaps;
  std::lock_guard lock(breakpoints_lock_);
  uint32_t end = address + length;
  for (uint32_t bp : breakpoints_) {
    if (bp >= address && bp < end) {
      overlaps.push_back(bp);
    }
  }
  return overlaps;
}

void XBDMDebugger::SuspendBreakpoints(
    const std::vector<uint32_t>& breakpoints) {
  for (uint32_t bp : breakpoints) {
    auto request = std::make_shared<BreakAddress>(bp, true);
    context_->SendCommandSync(request);
    if (!request->IsOK()) {
      LOG_DEBUGGER(error) << "Failed to remove transparent breakpoint at "
                          << std::hex << bp;
    }
  }
}

void XBDMDebugger::RestoreBreakpoints(const std::vector<uint32_t>& breakpoints,
                                      bool wait) {
  for (uint32_t bp : breakpoints) {
    auto restore_request = std::make_shared<BreakAddress>(bp, false);
    if (wait) {
      context_->SendCommandSync(restore_request);
      if (!restore_request->IsOK()) {
        LOG_DEBUGGER(error)
            << "Failed to restore transparent breakpoint at " << std::hex << bp;
      }
    } else {
      context_->SendCommand(restore_request);
    }
  }
}

std::optional<std::vector<uint8_t>> XBDMDebugger::GetMemory(uint32_t address,
                                                            uint32_t length,
                                                            bool validate) {
  if (validate && !ValidateMemoryAccess(address, length)) {
    return std::nullopt;
  }

  std::vector<uint32_t> overlaps = GetActiveBreakpointsInRange(address, length);
  SuspendBreakpoints(overlaps);

  auto request = std::make_shared<GetMemBinary>(address, length);
  context_->SendCommandSync(request);

  RestoreBreakpoints(overlaps);

  if (!request->IsOK()) {
    LOG_DEBUGGER(error) << "Failed to read memory " << request->status << " "
                        << request->message;
    return std::nullopt;
  }

  return request->data;
}

std::optional<uint32_t> XBDMDebugger::GetDWORD(uint32_t address) {
  auto raw = GetMemory(address, 4);
  if (!raw.has_value()) {
    return std::nullopt;
  }

  return *reinterpret_cast<uint32_t*>(raw->data());
}

bool XBDMDebugger::SetMemory(uint32_t address,
                             const std::vector<uint8_t>& data) {
  if (!ValidateMemoryAccess(address, data.size(), true)) {
    return false;
  }

  auto request = std::make_shared<SetMem>(address, data);
  context_->SendCommandSync(request);
  return request->IsOK();
}

void XBDMDebugger::SetBreakpointCondition(BreakpointType breakpoint_type,
                                          uint32_t address,
                                          const std::string& condition) {
  std::lock_guard lock(conditions_lock_);
  auto key = std::make_pair(breakpoint_type, address);

  if (condition.empty()) {
    breakpoint_conditions_.erase(key);
  } else {
    breakpoint_conditions_[key] = condition;
  }
}

void XBDMDebugger::RemoveBreakpointCondition(BreakpointType breakpoint_type,
                                             uint32_t address) {
  std::lock_guard lock(conditions_lock_);
  breakpoint_conditions_.erase(std::make_pair(breakpoint_type, address));
}

std::optional<std::string> XBDMDebugger::FindBreakpointCondition(
    BreakpointType breakpoint_type, uint32_t address) const {
  std::lock_guard lock(conditions_lock_);
  auto entry =
      breakpoint_conditions_.find(std::make_pair(breakpoint_type, address));
  if (entry == breakpoint_conditions_.end()) {
    return std::nullopt;
  }

  return entry->second;
}

bool XBDMDebugger::AddBreakpoint(uint32_t address) {
  std::lock_guard lock(breakpoints_lock_);
  auto request = std::make_shared<BreakAddress>(address);
  context_->SendCommandSync(request);
  if (request->IsOK()) {
    breakpoints_.insert(address);
    return true;
  }
  return false;
}

bool XBDMDebugger::AddReadWatch(uint32_t address, uint32_t length) {
  auto request = std::make_shared<BreakOnRead>(address, length);
  context_->SendCommandSync(request);
  return request->IsOK();
}

bool XBDMDebugger::AddWriteWatch(uint32_t address, uint32_t length) {
  auto request = std::make_shared<BreakOnWrite>(address, length);
  context_->SendCommandSync(request);
  return request->IsOK();
}

bool XBDMDebugger::RemoveBreakpoint(uint32_t address) {
  std::lock_guard lock(breakpoints_lock_);
  auto request = std::make_shared<BreakAddress>(address, true);
  context_->SendCommandSync(request);
  if (request->IsOK()) {
    breakpoints_.erase(address);
    return true;
  }
  return false;
}

bool XBDMDebugger::RemoveReadWatch(uint32_t address, uint32_t length) {
  auto request = std::make_shared<BreakOnRead>(address, length, true);
  context_->SendCommandSync(request);
  return request->IsOK();
}

bool XBDMDebugger::RemoveWriteWatch(uint32_t address, uint32_t length) {
  auto request = std::make_shared<BreakOnWrite>(address, length, true);
  context_->SendCommandSync(request);
  return request->IsOK();
}

bool XBDMDebugger::ValidateMemoryAccess(uint32_t address, uint32_t length,
                                        bool is_write) {
  assert(length && "Zero sized memory access");
  std::lock_guard lock(memory_regions_lock_);
  if (memory_regions_.empty()) {
    LOG_DEBUGGER(warning) << "No memory regions mapped, assuming access is OK.";
    return true;
  }

  uint32_t start = address;
  uint32_t end = address + length - 1;
  for (auto& region : memory_regions_) {
    if (region->Contains(start)) {
      if (region->Contains(end)) {
        if (is_write && !region->IsWritable()) {
          return false;
        }
        return true;
      }
      start = region->end;
    }
  }

  return false;
}

std::shared_ptr<Module> XBDMDebugger::GetModule(
    const std::string& module_name) {
  auto modules = Modules();
  for (auto& module : modules) {
    if (module.second->name == module_name) {
      return module.second;
    }
  }
  return nullptr;
}
