//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "lldb/Target/TargetGroup.h"
#include "lldb/Core/Debugger.h"
#include "lldb/Host/ProcessRunLock.h"
#include "lldb/Target/Process.h"
#include "lldb/Target/StopInfo.h"
#include "lldb/Target/Target.h"
#include "lldb/Target/TargetGroupList.h"
#include "lldb/Target/TargetList.h"
#include "lldb/Target/Thread.h"
#include "lldb/Target/ThreadList.h"
#include "lldb/Target/UnixSignals.h"
#include "lldb/Utility/Event.h"
#include "lldb/Utility/LLDBLog.h"
#include "lldb/Utility/Listener.h"
#include "lldb/Utility/Log.h"
#include "lldb/Utility/State.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/Support/FormatVariadic.h"

#include <algorithm>
#include <cassert>
#include <chrono>

using namespace lldb;
using namespace lldb_private;

char TargetGroup::ID;
char TargetGroupWithRunControl::ID;
char TargetGroupCPUAndAccelerators::ID;

TargetGroup::TargetGroup(TargetGroupList &group_list,
                         llvm::StringRef description)
    : m_debugger_wp(group_list.m_debugger.shared_from_this()),
      m_description(description), m_mutex(group_list.m_mutex) {}

TargetGroup::~TargetGroup() {
  assert(m_entries.empty() &&
         "target group destroyed while it still contains targets");
}

llvm::Error TargetGroup::ValidateTargetAddition(const TargetSP &, Role) const {
  return llvm::Error::success();
}

TargetGroupCPUAndAccelerators::TargetGroupCPUAndAccelerators(
    TargetGroupList &group_list, llvm::StringRef description)
    : Base(group_list, description) {}

llvm::Error
TargetGroupCPUAndAccelerators::ValidateTargetAddition(const TargetSP &,
                                                      Role role) const {
  switch (role) {
  case Role::CPU:
    if (!GetTargets().empty())
      return llvm::createStringError(
          "the CPU target must be the first target in the group");
    break;
  case Role::Accelerator:
    if (GetTargets(Role::CPU).size() != 1)
      return llvm::createStringError(
          "the group must contain one CPU target before adding accelerators");
    break;
  }
  return llvm::Error::success();
}

TargetSP TargetGroupCPUAndAccelerators::GetCPUTarget() const {
  std::vector<TargetSP> cpu_targets = GetTargets(Role::CPU);
  assert(cpu_targets.size() <= 1 &&
         "CPU and accelerator group contains multiple CPU targets");
  return cpu_targets.empty() ? nullptr : cpu_targets.front();
}

bool TargetGroupCPUAndAccelerators::IsRunControlEnabled() const {
  TargetSP cpu_target_sp = GetCPUTarget();
  return cpu_target_sp && cpu_target_sp->GetGroupStopPeers();
}

std::vector<std::vector<ProcessSP>>
TargetGroupCPUAndAccelerators::GetPhases() const {
  // The CPU, and then the accelerators together. A plug-in can make the CPU's
  // private state thread wait for an accelerator to stop or to resume, and
  // the CPU cannot stop until that has happened. So a group stop leaves the
  // accelerators running until the CPU has stopped, and a group resume
  // resumes them before the CPU, which could otherwise wait for them.
  std::vector<std::vector<ProcessSP>> phases;
  for (Role role : {Role::CPU, Role::Accelerator}) {
    std::vector<ProcessSP> &phase = phases.emplace_back();
    for (const TargetSP &target_sp : GetTargets(role)) {
      ProcessSP process_sp = target_sp->GetProcessSP();
      if (process_sp && process_sp->IsAlive())
        phase.push_back(std::move(process_sp));
    }
  }
  return phases;
}

llvm::Error TargetGroup::AddTarget(const TargetSP &target_sp, Role role) {
  if (!target_sp)
    return llvm::createStringError(
        "cannot add a null target to a target group");
  if (!target_sp->IsValid())
    return llvm::createStringError(
        "cannot add an invalid target to a target group");

  DebuggerSP debugger_sp = m_debugger_wp.lock();
  if (!debugger_sp)
    return llvm::createStringError("target group's debugger no longer exists");
  if (&target_sp->GetDebugger() != debugger_sp.get())
    return llvm::createStringError("target belongs to a different debugger");

  std::lock_guard<std::recursive_mutex> guard(*m_mutex);
  for (const Entry &entry : m_entries) {
    TargetSP member_sp = entry.target_wp.lock();
    assert(member_sp && "target did not remove itself from its target group");
    if (!member_sp)
      continue;
    if (member_sp != target_sp)
      continue;
    if (entry.role == role)
      return llvm::Error::success();
    return llvm::createStringError(
        "target is already in the group with a different role");
  }

  if (llvm::Error error = ValidateTargetAddition(target_sp, role))
    return error;

  m_entries.push_back({target_sp, role});
  target_sp->AddTargetGroup(shared_from_this());
  return llvm::Error::success();
}

bool TargetGroup::RemoveTarget(const TargetSP &target_sp) {
  if (!target_sp)
    return false;

  std::lock_guard<std::recursive_mutex> guard(*m_mutex);
  bool removed = false;
  auto it = std::remove_if(
      m_entries.begin(), m_entries.end(), [&](const Entry &entry) {
        TargetSP member_sp = entry.target_wp.lock();
        assert(member_sp && "target did not remove itself from its "
                            "target group");
        if (member_sp == target_sp) {
          removed = true;
          return true;
        }
        return false;
      });
  m_entries.erase(it, m_entries.end());
  if (removed)
    target_sp->RemoveTargetGroup(this);
  return removed;
}

std::optional<TargetGroup::Role>
TargetGroup::GetRole(const TargetSP &target_sp) const {
  if (!target_sp)
    return std::nullopt;

  std::lock_guard<std::recursive_mutex> guard(*m_mutex);
  for (const Entry &entry : m_entries) {
    TargetSP member_sp = entry.target_wp.lock();
    assert(member_sp && "target did not remove itself from its target group");
    if (member_sp == target_sp)
      return entry.role;
  }
  return std::nullopt;
}

std::vector<TargetSP> TargetGroup::GetTargets() const {
  std::vector<TargetSP> targets;
  std::lock_guard<std::recursive_mutex> guard(*m_mutex);
  for (const Entry &entry : m_entries) {
    TargetSP target_sp = entry.target_wp.lock();
    assert(target_sp && "target did not remove itself from its target group");
    if (target_sp)
      targets.push_back(std::move(target_sp));
  }
  return targets;
}

std::vector<TargetSP> TargetGroup::GetTargets(Role role) const {
  std::vector<TargetSP> targets;
  std::lock_guard<std::recursive_mutex> guard(*m_mutex);
  for (const Entry &entry : m_entries) {
    if (entry.role != role)
      continue;
    TargetSP target_sp = entry.target_wp.lock();
    assert(target_sp && "target did not remove itself from its target group");
    if (target_sp)
      targets.push_back(std::move(target_sp));
  }
  return targets;
}

//===----------------------------------------------------------------------===//
// TargetGroupWithRunControl
//===----------------------------------------------------------------------===//

/// Name \p target as "target list" numbers it.
static std::string GetTargetName(Target &target) {
  const uint32_t index = target.GetDebugger().GetTargetList().GetIndexOfTarget(
      target.shared_from_this());
  if (index == UINT32_MAX)
    return "a target";
  return llvm::formatv("target #{0}", index).str();
}

static void ReportWarning(Process &process, std::string message) {
  LLDB_LOG(GetLog(LLDBLog::Process), "{0}", message);
  Debugger::ReportWarning(std::move(message),
                          process.GetTarget().GetDebugger().GetID());
}

/// Whether the user runs \p process. Process::Resume takes the run lock, and
/// the delivery of the stop that ends the run releases it. The public state
/// follows the resume later, when the running event is delivered.
static bool IsRunLockTaken(Process &process) {
  ProcessRunLock::ProcessRunLocker locker;
  return !locker.TryLock(&process.GetRunLock());
}

/// Whether \p process is stopped for the user, with nothing under way that
/// runs it again.
static bool IsStopped(Process &process) {
  if (IsRunLockTaken(process))
    return false;
  // An expression that the user evaluates runs the process without the run
  // lock: the process stays stopped for the user, whatever its state says.
  if (process.GetModIDRef().IsRunningExpression())
    return true;
  // A stop whose delivery continued the process, as a breakpoint command can,
  // takes no run lock either.
  return process.IsStoppedForUser();
}

/// End the run of \p process, whose stop was just delivered on this thread.
/// The delivery does that itself, unless a listener that is not an internal
/// one, such as that of a halt on another thread, hijacked the process
/// meanwhile. Process::WaitForProcessToStop covers the same case.
static void EndRun(Process &process) {
  if (process.StateChangedIsExternallyHijacked())
    process.GetRunLock().SetStopped();
}

/// Whether \p process runs, or is about to, and a group stop has to stop it.
static bool IsRunningOrResuming(Process &process) {
  if (IsStopped(process))
    return false;
  const StateType state = process.GetState();
  return state == eStateRunning || state == eStateStepping ||
         state == eStateStopped;
}

/// Deliver the state changes of \p process that wait in \p listener_sp, in
/// order, and leave them there for their consumer. That brings the public
/// state of the process up to date: a stop releases the run lock only if the
/// running event of its run was delivered first. The caller has hijacked the
/// events of the process, so that no new event joins these meanwhile.
static void DeliverQueuedEvents(Process &process,
                                const ListenerSP &listener_sp) {
  if (!listener_sp)
    return;
  std::vector<EventSP> events;
  EventSP event_sp;
  while (listener_sp->GetEventForBroadcasterWithType(
      &process, Process::eBroadcastBitStateChanged, event_sp,
      std::chrono::seconds(0)))
    events.push_back(std::move(event_sp));
  for (EventSP &queued_event_sp : events)
    listener_sp->AddEvent(queued_event_sp);
}

/// Show the stop of \p process, which the group interrupted, as a sync with
/// \p sync_target_sp. If a thread stopped for a reason of its own at the same
/// moment, the stop stays as it is.
static void SetTargetSyncStopInfo(Process &process,
                                  const TargetSP &sync_target_sp) {
  UnixSignalsSP signals_sp = process.GetUnixSignals();
  const int32_t sigstop = signals_sp
                              ? signals_sp->GetSignalNumberFromName("SIGSTOP")
                              : LLDB_INVALID_SIGNAL_NUMBER;
  const int32_t sigint = signals_sp
                             ? signals_sp->GetSignalNumberFromName("SIGINT")
                             : LLDB_INVALID_SIGNAL_NUMBER;
  ThreadList &threads = process.GetThreadList();
  std::lock_guard<std::recursive_mutex> guard(threads.GetMutex());
  std::vector<ThreadSP> interrupted_threads;
  for (const ThreadSP &thread_sp : threads.Threads()) {
    StopInfoSP stop_info_sp = thread_sp->GetStopInfo();
    if (!stop_info_sp)
      continue;
    // An interrupt shows as itself, or as the signal the server stops the
    // process with. One that lands in a step shows as the trace or internal
    // breakpoint stop that ends the step's current move, unless that stop
    // completed the step.
    const bool completed_plan = thread_sp->GetCompletedPlan() != nullptr;
    bool interrupted = false;
    switch (stop_info_sp->GetStopReason()) {
    case eStopReasonNone:
    case eStopReasonTargetSync:
      continue;
    case eStopReasonInterrupt:
      interrupted = true;
      break;
    case eStopReasonSignal: {
      const int32_t signo = stop_info_sp->GetValue();
      interrupted = signo == sigstop || signo == sigint;
      break;
    }
    case eStopReasonTrace:
      interrupted = !completed_plan;
      break;
    case eStopReasonBreakpoint:
      interrupted = !completed_plan && !stop_info_sp->ShouldSelect();
      break;
    default:
      break;
    }
    if (!interrupted)
      return;
    interrupted_threads.push_back(thread_sp);
  }
  // A process whose threads have no stop reason reports the stop on its
  // first thread.
  if (interrupted_threads.empty())
    if (ThreadSP thread_sp = threads.GetThreadAtIndex(0))
      interrupted_threads.push_back(thread_sp);
  for (const ThreadSP &thread_sp : interrupted_threads)
    thread_sp->SetStopInfo(
        StopInfo::CreateStopReasonTargetSync(*thread_sp, sync_target_sp));
}

static constexpr const char *g_resume_refused =
    "cannot resume while the target group is stopping or resuming its targets";

namespace {
/// A process that a group stop has interrupted and waits for.
struct InterruptedProcess {
  ProcessSP process_sp;
  /// When the group stop gives up on the process.
  std::chrono::steady_clock::time_point deadline;
  /// When the group stop interrupts the process again.
  std::chrono::steady_clock::time_point next_interrupt;
  /// The events of the process that the group stop has delivered.
  std::vector<EventSP> events;
};
} // namespace

/// End the hijack of the events of \p process by \p listener_sp. Then give
/// \p events, which that listener delivered, and what it still holds of the
/// process back for their usual consumers.
static void GiveBackEvents(Process &process, const ListenerSP &listener_sp,
                           std::vector<EventSP> &events) {
  process.RestoreProcessEvents();
  EventSP event_sp;
  while (listener_sp->GetEventForBroadcaster(&process, event_sp,
                                             std::chrono::seconds(0)))
    events.push_back(std::move(event_sp));
  // The events go where the events of the process go now.
  for (EventSP &given_back_event_sp : events)
    process.BroadcastEvent(given_back_event_sp);
}

/// Stop those of \p processes that run. Each of them is interrupted before
/// any of them is waited for, so that one that is slow to stop does not keep
/// the others running. Their stops are then waited for on this thread, each
/// for up to its process's interrupt timeout. The events of the processes are
/// delivered on this thread meanwhile, and are given back for their usual
/// consumers as each process stops.
///
/// Process::Halt does not fit here. It refuses a process that was resumed and
/// whose running event is not delivered yet, it broadcasts the stop before
/// its caller can show it as a sync with another target, and it waits for one
/// process at a time.
///
/// \param[in] sync_target_sp
///     The target whose stop these processes stop for.
///
/// \param[in] sync_listener_sp
///     The listener of a synchronous group resume, if one is waiting.
///
/// \param[out] interrupted_a_process
///     Whether one of the processes ran.
///
/// \return
///     The processes that did not stop in time, and still run.
static std::vector<ProcessSP>
StopProcesses(const std::vector<ProcessSP> &processes,
              const TargetSP &sync_target_sp,
              const ListenerSP &sync_listener_sp, bool &interrupted_a_process) {
  using Clock = std::chrono::steady_clock;
  // An interrupt that reaches a process before it runs is ignored. Send
  // another after this long without an event of the process.
  constexpr std::chrono::seconds interrupt_interval(1);
  Log *log = GetLog(LLDBLog::Process);
  interrupted_a_process = false;

  // The events of the processes come to this listener from here on. It has
  // the name of a synchronous resume's listener: Process treats a stop that
  // such a listener delivers as a stop for the user, which runs the stop's
  // hooks and releases the run lock.
  ListenerSP listener_sp = Listener::MakeListener(
      Process::ResumeSynchronousHijackListenerName.data());

  // Take over the events of every process, and deliver what each of them
  // broadcast before. That may include a stop of its own that is already on
  // its way, which an interrupt could no longer produce.
  std::vector<ProcessSP> hijacked_processes;
  for (const ProcessSP &process_sp : processes) {
    Process &process = *process_sp;
    // A process that evaluates an expression for the user is stopped for the
    // user, and its events stay with the expression.
    if (!IsRunLockTaken(process) && process.GetModIDRef().IsRunningExpression())
      continue;
    process.HijackProcessEvents(listener_sp);
    DeliverQueuedEvents(process, process.GetPrimaryListener());
    DeliverQueuedEvents(process, sync_listener_sp);
    hijacked_processes.push_back(process_sp);
  }

  // Interrupt every process that runs.
  std::vector<InterruptedProcess> waiting;
  for (const ProcessSP &process_sp : hijacked_processes) {
    Process &process = *process_sp;
    if (!IsRunningOrResuming(process)) {
      std::vector<EventSP> no_events;
      GiveBackEvents(process, listener_sp, no_events);
      continue;
    }
    LLDB_LOG(log, "pid {0}: interrupting", process.GetID());
    interrupted_a_process = true;
    process.SendAsyncInterrupt();
    const Clock::time_point now = Clock::now();
    waiting.push_back({process_sp,
                       now + process.GetInterruptTimeout(),
                       now + interrupt_interval,
                       {}});
  }

  std::vector<ProcessSP> timed_out_processes;
  while (!waiting.empty()) {
    const Clock::time_point now = Clock::now();
    Clock::time_point wake_up_time = Clock::time_point::max();
    for (auto it = waiting.begin(); it != waiting.end();) {
      Process &process = *it->process_sp;
      // A process that exited, or whose stop went another way, is done too.
      bool is_done = !IsRunningOrResuming(process);
      // A process is late only if no event of it waits to be delivered: this
      // thread may have spent the time on the events of another process.
      if (!is_done && now >= it->deadline &&
          !listener_sp->PeekAtNextEventForBroadcasterWithType(
              &process, Process::eBroadcastBitStateChanged)) {
        LLDB_LOG(log, "pid {0}: did not stop in time, state = {1}",
                 process.GetID(), StateAsCString(process.GetState()));
        timed_out_processes.push_back(it->process_sp);
        is_done = true;
      }
      if (is_done) {
        GiveBackEvents(process, listener_sp, it->events);
        it = waiting.erase(it);
        continue;
      }
      if (now >= it->next_interrupt) {
        process.SendAsyncInterrupt();
        it->next_interrupt = now + interrupt_interval;
      }
      wake_up_time = std::min({wake_up_time, it->deadline, it->next_interrupt});
      ++it;
    }
    if (waiting.empty())
      break;

    // Wait for the next event of any of the processes.
    const Clock::time_point wait_start = Clock::now();
    const Clock::duration timeout =
        std::max(Clock::duration::zero(), wake_up_time - wait_start);
    EventSP event_sp;
    if (!listener_sp->GetEventForBroadcasterWithType(
            /*broadcaster=*/nullptr, Process::eBroadcastBitStateChanged,
            event_sp,
            std::chrono::duration_cast<std::chrono::microseconds>(timeout)))
      continue;
    auto it = llvm::find_if(waiting, [&](const InterruptedProcess &entry) {
      return event_sp->BroadcasterIs(entry.process_sp.get());
    });
    if (it == waiting.end())
      continue;
    Process &process = *it->process_sp;
    it->events.push_back(event_sp);
    if (!StateIsStoppedState(
            Process::ProcessEventData::GetStateFromEvent(event_sp.get()),
            /*must_exist=*/false) ||
        Process::ProcessEventData::GetRestartedFromEvent(event_sp.get())) {
      // The process runs, as after a stop of its own that continued.
      // Interrupt it again right away.
      it->next_interrupt = now;
      continue;
    }

    LLDB_LOG(log, "pid {0}: stopped", process.GetID());
    EndRun(process);
    if (Process::ProcessEventData::GetStateFromEvent(event_sp.get()) ==
            eStateStopped &&
        Process::ProcessEventData::GetInterruptedFromEvent(event_sp.get()))
      SetTargetSyncStopInfo(process, sync_target_sp);
    GiveBackEvents(process, listener_sp, it->events);
    waiting.erase(it);
  }
  return timed_out_processes;
}

TargetGroupWithRunControl::TargetGroupWithRunControl(
    TargetGroupList &group_list, llvm::StringRef description)
    : Base(group_list, description) {}

std::shared_ptr<TargetGroupWithRunControl>
TargetGroupWithRunControl::GetEnabledGroup(Process &process) {
  std::shared_ptr<TargetGroupWithRunControl> group_sp =
      process.GetTarget()
          .GetFirstTargetGroupOfType<TargetGroupWithRunControl>();
  if (group_sp && group_sp->IsRunControlEnabled())
    return group_sp;
  return nullptr;
}

std::vector<ProcessSP> TargetGroupWithRunControl::GetLiveProcesses() const {
  const std::vector<std::vector<ProcessSP>> phases = GetPhases();
  std::vector<ProcessSP> processes;
  for (const std::vector<ProcessSP> &phase : llvm::reverse(phases))
    llvm::append_range(processes, phase);
  return processes;
}

bool TargetGroupWithRunControl::IsOnPrivateStateThread() const {
  return llvm::any_of(GetLiveProcesses(), [](const ProcessSP &process_sp) {
    return process_sp->CurrentThreadIsPrivateStateThread();
  });
}

void TargetGroupWithRunControl::EndOperation() {
  {
    std::lock_guard<std::mutex> guard(m_run_mutex);
    m_operation_in_progress = false;
  }
  m_run_cv.notify_all();
}

void TargetGroupWithRunControl::ProcessDidStop(Process &process) {
  std::shared_ptr<TargetGroupWithRunControl> group_sp =
      GetEnabledGroup(process);
  if (!group_sp)
    return;
  // A process that was never resumed stops for the first time: the stop that
  // ends its launch, its attach or its connect.
  if (process.GetResumeID() == 0)
    return;
  // A stop that an internal operation hijacked is that operation's, such as
  // the stop that ends an expression or the one before a detach.
  if (process.IsHijackedForEvent(Process::eBroadcastBitStateChanged) &&
      !process.StateChangedIsHijackedForSynchronousResume())
    return;
  group_sp->StopPeers(process);
}

void TargetGroupWithRunControl::StopPeers(Process &initiator) {
  if (IsOnPrivateStateThread())
    return;

  ListenerSP sync_listener_sp;
  {
    std::unique_lock<std::mutex> lock(m_run_mutex);
    // A stop that the operation on this thread delivered.
    if (m_operation_in_progress &&
        m_operation_thread == std::this_thread::get_id())
      return;
    // A stop delivered on another thread during an operation waits for it to
    // end, and then stops the group: a group resume can have just resumed
    // the processes that this stop has to stop.
    if (!m_run_cv.wait_for(lock, initiator.GetInterruptTimeout(),
                           [this] { return !m_operation_in_progress; })) {
      lock.unlock();
      ReportWarning(initiator,
                    llvm::formatv("{0} stopped, but its target group is busy: "
                                  "not stopping the group's other targets",
                                  GetTargetName(initiator.GetTarget()))
                        .str());
      return;
    }
    m_operation_in_progress = true;
    m_operation_thread = std::this_thread::get_id();
    sync_listener_sp = m_sync_listener_sp;
  }
  auto end_operation = llvm::make_scope_exit([this] { EndOperation(); });

  // The operation that was waited for may have resumed the initiator.
  if (initiator.GetState() != eStateStopped || IsRunLockTaken(initiator))
    return;

  Log *log = GetLog(LLDBLog::Process);
  const TargetSP initiator_target_sp = initiator.GetTarget().shared_from_this();
  LLDB_LOG(log, "{0} stops its target group",
           GetTargetName(*initiator_target_sp));
  // One phase at a time, in the order of GetPhases().
  bool interrupted_a_peer = false;
  for (std::vector<ProcessSP> &peers : GetPhases()) {
    llvm::erase(peers, initiator.shared_from_this());

    bool interrupted_a_process = false;
    const std::vector<ProcessSP> timed_out_processes = StopProcesses(
        peers, initiator_target_sp, sync_listener_sp, interrupted_a_process);
    interrupted_a_peer |= interrupted_a_process;
    // A peer that did not stop in time keeps running.
    for (const ProcessSP &process_sp : timed_out_processes) {
      ReportWarning(initiator,
                    llvm::formatv("{0} did not stop with its target group "
                                  "within {1} seconds",
                                  GetTargetName(process_sp->GetTarget()),
                                  process_sp->GetInterruptTimeout().count())
                        .str());
      std::lock_guard<std::mutex> guard(m_run_mutex);
      if (m_sync_process_wp.lock() == process_sp)
        m_sync_stop_failed = true;
    }
  }
  // The target that stopped the others is the one to look at.
  if (interrupted_a_peer)
    initiator_target_sp->GetDebugger().GetTargetList().SetSelectedTarget(
        initiator_target_sp);
}

std::optional<Status> TargetGroupWithRunControl::Resume(Process &process) {
  if (std::shared_ptr<TargetGroupWithRunControl> group_sp =
          GetEnabledGroup(process))
    return group_sp->ResumeProcesses(process, /*stream=*/nullptr,
                                     /*synchronous=*/false);
  return std::nullopt;
}

std::optional<Status>
TargetGroupWithRunControl::ResumeSynchronous(Process &process, Stream *stream) {
  if (std::shared_ptr<TargetGroupWithRunControl> group_sp =
          GetEnabledGroup(process))
    return group_sp->ResumeProcesses(process, stream, /*synchronous=*/true);
  return std::nullopt;
}

std::optional<Status>
TargetGroupWithRunControl::ResumeProcesses(Process &initiator, Stream *stream,
                                           bool synchronous) {
  // A resume on a private state thread is a plug-in's.
  if (IsOnPrivateStateThread())
    return std::nullopt;
  // There is nothing to add to the resume of a process that is alone, or to
  // one that fails because the process runs already.
  const std::vector<ProcessSP> processes = GetLiveProcesses();
  if (processes.size() < 2 || initiator.GetState() != eStateStopped ||
      IsRunLockTaken(initiator))
    return std::nullopt;
  ListenerSP sync_listener_sp;
  if (synchronous)
    sync_listener_sp = Listener::MakeListener(
        Process::ResumeSynchronousHijackListenerName.data());
  {
    std::lock_guard<std::mutex> guard(m_run_mutex);
    if (m_operation_in_progress) {
      // The operation's own resume of this process is let through, once.
      // Every other resume is refused until the operation ends, also one
      // from a callback that the operation runs on its thread.
      if (m_operation_thread == std::this_thread::get_id() &&
          m_resuming_process == &initiator) {
        m_resuming_process = nullptr;
        return std::nullopt;
      }
      return Status::FromErrorString(g_resume_refused);
    }
    // A synchronous resume lasts until the group has stopped again, and no
    // other thread resumes the group meanwhile. A synchronous resume from a
    // callback that the waiting thread runs outside an operation, as a
    // scripted stop hook can, resumes its process alone and waits for it, as
    // it does without a group.
    if (m_sync_listener_sp) {
      if (m_sync_thread != std::this_thread::get_id())
        return Status::FromErrorString(g_resume_refused);
      if (synchronous)
        return std::nullopt;
    }
    m_operation_in_progress = true;
    m_operation_thread = std::this_thread::get_id();
    if (synchronous) {
      m_sync_listener_sp = sync_listener_sp;
      m_sync_thread = std::this_thread::get_id();
      m_sync_process_wp = initiator.shared_from_this();
      m_sync_stop_failed = false;
    }
  }

  Log *log = GetLog(LLDBLog::Process);
  LLDB_LOG(log, "{0} resumes its target group{1}",
           GetTargetName(initiator.GetTarget()),
           synchronous ? " synchronously" : "");
  // In a synchronous resume, one listener receives the events of every
  // process, so that the stop of any of them is delivered on this thread,
  // where it stops the others. The events of a process that evaluates an
  // expression stay with the expression.
  std::vector<ProcessSP> hijacked_processes;
  if (synchronous) {
    for (const ProcessSP &process_sp : processes) {
      if (process_sp->GetModIDRef().IsRunningExpression())
        continue;
      process_sp->HijackProcessEvents(sync_listener_sp);
      hijacked_processes.push_back(process_sp);
    }
  }

  // Process::Resume comes back here for each process. That one call is let
  // through, and resumes its process alone.
  auto resume = [this](Process &process) {
    {
      std::lock_guard<std::mutex> guard(m_run_mutex);
      m_resuming_process = &process;
    }
    Status error = process.Resume();
    std::lock_guard<std::mutex> guard(m_run_mutex);
    m_resuming_process = nullptr;
    return error;
  };
  Status error;
  bool resumed_a_peer = false;
  for (const ProcessSP &process_sp : processes) {
    if (process_sp.get() == &initiator) {
      error = resume(initiator);
      if (error.Fail())
        break;
      continue;
    }
    // A peer that runs needs nothing, and one that evaluates an expression is
    // left to that.
    if (!IsStopped(*process_sp) ||
        process_sp->GetModIDRef().IsRunningExpression())
      continue;
    Status peer_error = resume(*process_sp);
    if (peer_error.Success()) {
      resumed_a_peer = true;
      continue;
    }
    ReportWarning(initiator,
                  llvm::formatv("failed to resume {0} with its target group: "
                                "{1}",
                                GetTargetName(process_sp->GetTarget()),
                                peer_error.AsCString())
                      .str());
  }
  EndOperation();

  if (error.Fail()) {
    // Keep the group together: stop again what was resumed.
    if (resumed_a_peer)
      StopPeers(initiator);
  } else if (synchronous) {
    // Nothing else may deliver what the processes broadcast before this
    // resume. A stop among that stops the group, as a later one does.
    for (const ProcessSP &process_sp : hijacked_processes)
      DeliverQueuedEvents(*process_sp, process_sp->GetPrimaryListener());
    error = WaitForSynchronousStop(initiator, sync_listener_sp, stream);
  }

  if (synchronous)
    EndSynchronousResume(sync_listener_sp, hijacked_processes, stream);
  return error;
}

Status TargetGroupWithRunControl::WaitForSynchronousStop(
    Process &initiator, const ListenerSP &listener_sp, Stream *stream) {
  // Deliver the events of every process until the initiator stops, and
  // report them as the debugger's event thread does. The stop of a peer stops
  // the group from here, the initiator included. Process::WaitForProcessToStop
  // reads the events of one process only.
  bool is_gone = false;
  while (true) {
    bool stop_failed = false;
    {
      std::lock_guard<std::mutex> guard(m_run_mutex);
      stop_failed = m_sync_stop_failed;
    }
    // Wake up regularly: a group stop on another thread that fails to stop
    // the initiator sends no event, and neither does an initiator whose last
    // event went to another listener. After a group stop that failed to stop
    // the initiator, only deliver what has arrived: the initiator may have
    // stopped since.
    EventSP event_sp;
    if (!listener_sp->GetEvent(event_sp,
                               std::chrono::seconds(stop_failed ? 0 : 1))) {
      if (stop_failed || is_gone)
        break;
      is_gone = !initiator.IsAlive();
      continue;
    }
    ProcessSP process_sp =
        Process::ProcessEventData::GetProcessFromEvent(event_sp.get());
    if (!process_sp)
      continue;
    bool pop_process_io_handler = true;
    Process::HandleProcessStateChangedEvent(
        event_sp, stream, SelectMostRelevantFrame, pop_process_io_handler);
    if (process_sp.get() != &initiator ||
        Process::ProcessEventData::GetRestartedFromEvent(event_sp.get()))
      continue;
    const StateType state =
        Process::ProcessEventData::GetStateFromEvent(event_sp.get());
    if (state == eStateDetached)
      break;
    if (StateIsStoppedState(state, /*must_exist=*/false)) {
      EndRun(initiator);
      return Status();
    }
  }
  return Status::FromErrorStringWithFormatv(
      "process not in stopped state after synchronous resume: {0}",
      StateAsCString(initiator.GetState()));
}

void TargetGroupWithRunControl::EndSynchronousResume(
    const ListenerSP &listener_sp,
    const std::vector<ProcessSP> &hijacked_processes, Stream *stream) {
  // A group stop on another thread hijacks the events of the process that it
  // stops, above this resume's listener. Let it finish, so that each takes
  // back its own listener, and hold the group while this one is taken back.
  // The wait needs no timeout of its own: an operation ends within the
  // timeouts of its processes.
  {
    std::unique_lock<std::mutex> lock(m_run_mutex);
    m_run_cv.wait(lock, [this] { return !m_operation_in_progress; });
    m_operation_in_progress = true;
    m_operation_thread = std::this_thread::get_id();
    m_sync_listener_sp.reset();
    m_sync_process_wp.reset();
  }
  for (const ProcessSP &process_sp : hijacked_processes)
    process_sp->RestoreProcessEvents();
  EndOperation();
  // Deliver what arrived after the stop, as nothing else reads this listener.
  EventSP event_sp;
  while (listener_sp->GetEvent(event_sp, std::chrono::seconds(0))) {
    bool pop_process_io_handler = true;
    Process::HandleProcessStateChangedEvent(
        event_sp, stream, SelectMostRelevantFrame, pop_process_io_handler);
  }
}
