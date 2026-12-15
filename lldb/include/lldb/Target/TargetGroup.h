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

/// A target group whose targets' processes resume together.
///
/// When the user resumes a process, the resuming thread resumes every stopped
/// process of the group, in the reverse of the order of GetPhases(). That is
/// a group operation. Only one runs at a time, on the thread that started it. Until
/// it ends, every other resume of a process of the group is refused, also
/// one from a callback that the operation runs on its own thread.
///
/// A process that evaluates an expression for the user counts as stopped,
/// and the group does not resume it.
///
/// Process calls Resume, which does nothing on a private state thread: a
/// resume there is a plug-in's and resumes that process only. A synchronous
/// resume, Process::ResumeSynchronous, is not covered: it resumes its
/// process only.
class TargetGroupWithRunControl
    : public llvm::RTTIExtends<TargetGroupWithRunControl, TargetGroup> {
  using Base = llvm::RTTIExtends<TargetGroupWithRunControl, TargetGroup>;

public:
  static char ID;

  /// Called first by Process::Resume.
  ///
  /// \return
  ///     std::nullopt if the caller should resume \p process alone, as
  ///     without a group. Otherwise the group handled the request and this is
  ///     its result: it resumed its stopped processes, or it refused the
  ///     resume because a group operation is in progress.
  static std::optional<Status> Resume(Process &process);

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

  std::optional<Status> ResumeProcesses(Process &initiator);
  void EndOperation();

  /// Protects the members below. Not held while calling into a Process.
  std::mutex m_run_mutex;
  /// Whether a group operation is in progress, and the thread that runs it.
  bool m_operation_in_progress = false;
  std::thread::id m_operation_thread;
  /// The process that the operation is resuming with Process::Resume, which
  /// calls back into the group: the one resume that an operation lets
  /// through.
  Process *m_resuming_process = nullptr;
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
