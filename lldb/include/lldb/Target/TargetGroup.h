//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_TARGET_TARGETGROUP_H
#define LLDB_TARGET_TARGETGROUP_H

#include "lldb/Utility/Status.h"
#include "lldb/lldb-forward.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/ExtensibleRTTI.h"

#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace lldb_private {

class TargetGroupList;

/// A group of related targets and the roles they play in that relationship.
///
/// Target::Destroy() automatically removes a target from all its groups;
/// clients do not need to remove memberships during target destruction.
class TargetGroup : public llvm::RTTIExtends<TargetGroup, llvm::RTTIRoot>,
                    public std::enable_shared_from_this<TargetGroup> {
public:
  static char ID;

  /// Describes the part a target plays in this group.
  enum class Role {
    CPU,
    Accelerator,
  };

  /// Target groups have identity and maintain backlinks in their member
  /// targets, so they cannot be copied or moved. Create one with
  /// Debugger::GetTargetGroupList().CreateTargetGroup().
  TargetGroup(const TargetGroup &) = delete;
  TargetGroup &operator=(const TargetGroup &) = delete;
  TargetGroup(TargetGroup &&) = delete;
  TargetGroup &operator=(TargetGroup &&) = delete;
  ~TargetGroup() override;

  llvm::StringRef GetDescription() const { return m_description; }

  /// Add \p target_sp to the group with \p role. Adding an existing member
  /// succeeds only when its role matches \p role.
  llvm::Error AddTarget(const lldb::TargetSP &target_sp, Role role);

  /// Remove \p target_sp from the group.
  bool RemoveTarget(const lldb::TargetSP &target_sp);

  /// Return the role assigned to \p target_sp, if it is a member.
  std::optional<Role> GetRole(const lldb::TargetSP &target_sp) const;

  /// Return every target in the group.
  std::vector<lldb::TargetSP> GetTargets() const;

  /// Return targets whose role is \p role.
  std::vector<lldb::TargetSP> GetTargets(Role role) const;

protected:
  TargetGroup(TargetGroupList &group_list, llvm::StringRef description);

  /// Validate a new membership while the membership lock is held. Success
  /// accepts the addition; an error rejects it without modifying the group.
  /// Overrides may inspect existing members through GetTargets or GetRole.
  /// Removing a target is not validated.
  virtual llvm::Error ValidateTargetAddition(const lldb::TargetSP &target_sp,
                                             Role role) const;

private:
  friend class TargetGroupList;

  struct Entry {
    lldb::TargetWP target_wp;
    Role role;
  };

  lldb::DebuggerWP m_debugger_wp;
  std::string m_description;
  std::shared_ptr<std::recursive_mutex> m_mutex;
  /// Targets are weakly held so membership does not extend their lifetime.
  std::vector<Entry> m_entries;
};

/// A target group whose targets' processes stop and resume together.
///
/// When a process of the group stops for the user, the thread that delivers
/// that stop interrupts the group's other running processes, and waits for
/// their stops before the stop is reported. When the user resumes a process,
/// the resuming thread resumes every stopped process of the group, in the
/// reverse of the order of GetPhases(). Both are group operations. Only one
/// runs at a time, on the thread that started it. Until it ends, every other
/// resume of a process of the group is refused, also one from a callback
/// that the operation runs on its own thread.
///
/// While a synchronous resume waits for the group to stop, a resume from
/// another thread is refused too.
///
/// A group stop stops the processes one phase of GetPhases() at a time. It
/// interrupts all the processes of a phase before it waits for any of them,
/// and waits for each for up to that process's
/// target.process.interrupt-timeout. The stop is complete when each
/// process has stopped or has run out of time. A process that ran out of time
/// keeps running, and a warning names it. The next group resume leaves it
/// alone, and the next group stop interrupts it again.
///
/// A process that evaluates an expression for the user counts as stopped:
/// the group does not resume it or interrupt it.
///
/// Process calls ProcessDidStop, Resume and ResumeSynchronous. None of them
/// does anything on a private state thread, where a resume is a plug-in's
/// and resumes that process only.
class TargetGroupWithRunControl
    : public llvm::RTTIExtends<TargetGroupWithRunControl, TargetGroup> {
  using Base = llvm::RTTIExtends<TargetGroupWithRunControl, TargetGroup>;

public:
  static char ID;

  /// Called where \p process has stopped for the user and will not restart.
  /// Stops the other processes of the process's group, and returns when the
  /// group stop is complete. Does nothing for a stop that an expression or
  /// another internal operation consumes, and for a process's first stop.
  static void ProcessDidStop(Process &process);

  /// Called first by Process::Resume.
  ///
  /// \return
  ///     std::nullopt if the caller should resume \p process alone, as
  ///     without a group. Otherwise the group handled the request and this is
  ///     its result: it resumed its stopped processes, or it refused the
  ///     resume because a group operation or another thread's synchronous
  ///     resume is in progress.
  static std::optional<Status> Resume(Process &process);

  /// Called first by Process::ResumeSynchronous. Does what Resume does, and
  /// then waits until \p process has stopped again and the group stop that
  /// follows the first stop of a process is complete. The stops of the
  /// group's processes are reported to \p stream. It also refuses the resume
  /// while another thread's synchronous resume waits.
  ///
  /// \return
  ///     As Resume. A resume that the group handled succeeds if \p process
  ///     has stopped or exited, as without a group, also when the group stop
  ///     left another process running. It fails if the group could not stop
  ///     \p process in time, and if \p process detached or went away
  ///     without an event.
  static std::optional<Status> ResumeSynchronous(Process &process,
                                                 Stream *stream);

protected:
  TargetGroupWithRunControl(TargetGroupList &group_list,
                            llvm::StringRef description);

  /// Whether the group's run control is enabled right now.
  virtual bool IsRunControlEnabled() const = 0;

  /// The live processes of the group, in phases. A group stop stops one phase
  /// at a time, in this order: it interrupts the processes of a phase
  /// together, and waits for them before it goes on to the next phase. A
  /// group resume resumes the phases in the reverse order. A process that can
  /// wait for others, as a plug-in can make a CPU wait for its accelerators,
  /// goes in an earlier phase than they do, so that it only runs while they
  /// run.
  virtual std::vector<std::vector<lldb::ProcessSP>> GetPhases() const = 0;

private:
  /// The group of \p process, if its run control is enabled right now.
  static std::shared_ptr<TargetGroupWithRunControl>
  GetEnabledGroup(Process &process);

  /// The processes of GetPhases(), in the order a group resume resumes them:
  /// the last phase first.
  std::vector<lldb::ProcessSP> GetLiveProcesses() const;

  /// Whether the calling thread is the private state thread of a process of
  /// the group.
  bool IsOnPrivateStateThread() const;

  void StopPeers(Process &initiator);
  std::optional<Status> ResumeProcesses(Process &initiator, Stream *stream,
                                        bool synchronous);
  Status WaitForSynchronousStop(Process &initiator,
                                const lldb::ListenerSP &listener_sp,
                                Stream *stream);
  void
  EndSynchronousResume(const lldb::ListenerSP &listener_sp,
                       const std::vector<lldb::ProcessSP> &hijacked_processes,
                       Stream *stream);
  void EndOperation();

  /// Protects the members below. Not held while calling into a Process.
  std::mutex m_run_mutex;
  std::condition_variable m_run_cv;
  /// Whether a group operation is in progress, and the thread that runs it.
  bool m_operation_in_progress = false;
  std::thread::id m_operation_thread;
  /// The process that the operation is resuming with Process::Resume, which
  /// calls back into the group: the one resume that an operation lets
  /// through.
  Process *m_resuming_process = nullptr;
  /// During a synchronous resume: the listener that receives the events of
  /// the group's processes, except those that evaluate an expression, the
  /// thread that waits on it, the process the resume waits for, and whether
  /// a group stop failed to stop that process.
  lldb::ListenerSP m_sync_listener_sp;
  std::thread::id m_sync_thread;
  lldb::ProcessWP m_sync_process_wp;
  bool m_sync_stop_failed = false;
};

/// A group that accepts a CPU target as its first member, followed by
/// accelerator targets. Its run control is enabled while
/// target.group-stop-peers is set on the CPU target.
class TargetGroupCPUAndAccelerators final
    : public llvm::RTTIExtends<TargetGroupCPUAndAccelerators,
                               TargetGroupWithRunControl> {
  using Base = llvm::RTTIExtends<TargetGroupCPUAndAccelerators,
                                 TargetGroupWithRunControl>;

public:
  static char ID;

  /// Return the CPU target, or nullptr if the group has no CPU target.
  lldb::TargetSP GetCPUTarget() const;

private:
  friend class TargetGroupList;

  TargetGroupCPUAndAccelerators(TargetGroupList &group_list,
                                llvm::StringRef description);

  llvm::Error ValidateTargetAddition(const lldb::TargetSP &target_sp,
                                     Role role) const override;

  bool IsRunControlEnabled() const override;

  std::vector<std::vector<lldb::ProcessSP>> GetPhases() const override;
};

} // namespace lldb_private

#endif // LLDB_TARGET_TARGETGROUP_H
