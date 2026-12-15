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
#include "lldb/Target/Target.h"
#include "lldb/Target/TargetGroupList.h"
#include "lldb/Target/TargetList.h"
#include "lldb/Target/ThreadList.h"
#include "lldb/Utility/LLDBLog.h"
#include "lldb/Utility/Log.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/FormatVariadic.h"

#include <algorithm>
#include <cassert>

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

static constexpr const char *g_resume_refused =
    "cannot resume while the target group is resuming its targets";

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
  std::lock_guard<std::mutex> guard(m_run_mutex);
  m_operation_in_progress = false;
}

std::optional<Status> TargetGroupWithRunControl::Resume(Process &process) {
  if (std::shared_ptr<TargetGroupWithRunControl> group_sp =
          GetEnabledGroup(process))
    return group_sp->ResumeProcesses(process);
  return std::nullopt;
}

std::optional<Status>
TargetGroupWithRunControl::ResumeProcesses(Process &initiator) {
  // A resume on a private state thread is a plug-in's.
  if (IsOnPrivateStateThread())
    return std::nullopt;
  // There is nothing to add to the resume of a process that is alone, or to
  // one that fails because the process runs already.
  const std::vector<ProcessSP> processes = GetLiveProcesses();
  if (processes.size() < 2 || initiator.GetState() != eStateStopped ||
      IsRunLockTaken(initiator))
    return std::nullopt;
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
    m_operation_in_progress = true;
    m_operation_thread = std::this_thread::get_id();
  }

  Log *log = GetLog(LLDBLog::Process);
  LLDB_LOG(log, "{0} resumes its target group",
           GetTargetName(initiator.GetTarget()));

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
    if (peer_error.Success())
      continue;
    ReportWarning(initiator,
                  llvm::formatv("failed to resume {0} with its target group: "
                                "{1}",
                                GetTargetName(process_sp->GetTarget()),
                                peer_error.AsCString())
                      .str());
  }
  EndOperation();
  return error;
}
