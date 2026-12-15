//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "lldb/Target/TargetGroup.h"
#include "Plugins/Platform/Linux/PlatformLinux.h"
#include "TestingSupport/TestUtilities.h"
#include "lldb/Core/Debugger.h"
#include "lldb/Core/DebuggerEvents.h"
#include "lldb/Host/FileSystem.h"
#include "lldb/Host/HostInfo.h"
#include "lldb/Interpreter/CommandInterpreter.h"
#include "lldb/Interpreter/CommandReturnObject.h"
#include "lldb/Target/Platform.h"
#include "lldb/Target/Process.h"
#include "lldb/Target/StopInfo.h"
#include "lldb/Target/Target.h"
#include "lldb/Target/TargetGroupList.h"
#include "lldb/Target/TargetList.h"
#include "lldb/Target/Thread.h"
#include "lldb/Target/UnixSignals.h"
#include "lldb/Utility/ArchSpec.h"
#include "lldb/Utility/Event.h"
#include "lldb/Utility/Listener.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Casting.h"
#include "llvm/Testing/Support/Error.h"
#include "gtest/gtest.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <optional>
#include <thread>

using namespace lldb;
using namespace lldb_private;

namespace {
class TargetGroupTest : public ::testing::Test {
public:
  void SetUp() override {
    FileSystem::Initialize();
    HostInfo::Initialize();
    platform_linux::PlatformLinux::Initialize();
    ArchSpec arch("x86_64-pc-linux");
    PlatformSP platform_sp =
        platform_linux::PlatformLinux::CreateInstance(true, &arch);
    ASSERT_TRUE(platform_sp);
    Platform::SetHostPlatform(platform_sp);
  }

  void TearDown() override {
    platform_linux::PlatformLinux::Terminate();
    HostInfo::Terminate();
    FileSystem::Terminate();
  }

  TargetSP CreateTarget(Debugger &debugger) {
    ArchSpec arch("x86_64-pc-linux");
    TargetSP target_sp;
    PlatformSP platform_sp;
    Status error = debugger.GetTargetList().CreateTarget(
        debugger, "", arch, eLoadDependentsNo, platform_sp, target_sp);
    EXPECT_TRUE(error.Success());
    return target_sp;
  }
};

/// A thread that stops for the signal that the test gives it.
class GroupMemberThread : public Thread {
public:
  using Thread::Thread;
  ~GroupMemberThread() override { DestroyThread(); }

  void RefreshStateAfterStop() override {}
  RegisterContextSP GetRegisterContext() override { return nullptr; }
  RegisterContextSP CreateRegisterContextForFrame(StackFrame *frame) override {
    return nullptr;
  }
  bool CalculateStopInfo() override {
    SetStopInfo(StopInfo::CreateStopReasonWithSignal(*this, stop_signal));
    return true;
  }

  int stop_signal = LLDB_INVALID_SIGNAL_NUMBER;
};

/// A process that the test resumes and stops. It has no private state thread:
/// the test delivers its stops, and nothing answers an interrupt.
class GroupMemberProcess : public Process {
public:
  GroupMemberProcess(TargetSP target_sp, ListenerSP listener_sp,
                     std::vector<GroupMemberProcess *> &resume_log)
      : Process(target_sp, listener_sp), m_resume_log(resume_log) {
    m_private_state.SetValue(eStateStopped);
    SetPublicState(eStateStopped, /*restarted=*/false);
    m_stopped_for_user = true;
  }

  bool CanDebug(TargetSP target, bool plugin_specified_by_name) override {
    return true;
  }
  Status DoDestroy() override { return {}; }
  bool DestroyRequiresHalt() override { return false; }
  void RefreshStateAfterStop() override {}
  size_t DoReadMemory(const ProcessAddress &process_addr, void *buf,
                      size_t size, Status &error) override {
    return 0;
  }
  bool DoUpdateThreadList(ThreadList &old_thread_list,
                          ThreadList &new_thread_list) override {
    return false;
  }
  llvm::StringRef GetPluginName() override { return "GroupMember"; }

  Status DoResume(RunDirection direction) override {
    m_resume_log.push_back(this);
    in_resume = true;
    if (resume_gate.valid())
      resume_gate.wait();
    SetPrivateState(eStateRunning);
    SetPublicState(eStateRunning, /*restarted=*/false);
    return {};
  }

  /// Stop, and broadcast the stop as the private state thread would.
  void DeliverStop(bool interrupted = false) {
    SetPrivateState(eStateStopped);
    EventSP event_sp = GetStopEventForStopID(GetLastNaturalStopID());
    ProcessEventData::SetUpdateStateOnRemoval(event_sp.get());
    ProcessEventData::SetInterruptedInEvent(event_sp.get(), interrupted);
    BroadcastEvent(event_sp);
  }

  void WillPublicStop() override {
    if (on_public_stop)
      on_public_stop();
  }

  /// The state as the process's consumers see it. Without a private state
  /// thread, GetState() returns the private state.
  StateType GetPublicState() { return m_public_state.GetValue(); }

  /// Set by the test to keep DoResume from returning.
  std::shared_future<void> resume_gate;
  /// Set by the test to run on the thread that delivers a stop.
  std::function<void()> on_public_stop;
  std::atomic<bool> in_resume = false;

private:
  std::vector<GroupMemberProcess *> &m_resume_log;
};

/// A CPU process and an accelerator process in a group with run control.
class TargetGroupRunControlTest : public TargetGroupTest {
public:
  void SetUp() override {
    TargetGroupTest::SetUp();
    // A warning finds its debugger in the list of debuggers.
    std::call_once(TestUtilities::g_debugger_initialize_flag,
                   [] { Debugger::Initialize(nullptr); });
    m_debugger_sp = Debugger::CreateInstance();
    ASSERT_TRUE(m_debugger_sp);
    m_cpu_target_sp = CreateTarget(*m_debugger_sp);
    m_gpu_target_sp = CreateTarget(*m_debugger_sp);
    ASSERT_TRUE(m_cpu_target_sp);
    ASSERT_TRUE(m_gpu_target_sp);
    m_listener_sp = Listener::MakeListener("test-listener");
    m_cpu_sp = std::make_shared<GroupMemberProcess>(
        m_cpu_target_sp, m_listener_sp, m_resume_log);
    m_gpu_sp = std::make_shared<GroupMemberProcess>(
        m_gpu_target_sp, m_listener_sp, m_resume_log);
    m_cpu_target_sp->SetProcessSP(m_cpu_sp);
    m_gpu_target_sp->SetProcessSP(m_gpu_sp);
    // The group reads the setting of its CPU target.
    ASSERT_TRUE(m_cpu_target_sp
                    ->SetPropertyValue(nullptr, eVarSetOperationAssign,
                                       "group-stop-peers", "true")
                    .Success());

    auto group_sp =
        m_debugger_sp->GetTargetGroupList()
            .CreateTargetGroup<TargetGroupCPUAndAccelerators>("run control");
    ASSERT_TRUE(group_sp);
    ASSERT_THAT_ERROR(
        group_sp->AddTarget(m_cpu_target_sp, TargetGroup::Role::CPU),
        llvm::Succeeded());
    ASSERT_THAT_ERROR(
        group_sp->AddTarget(m_gpu_target_sp, TargetGroup::Role::Accelerator),
        llvm::Succeeded());

    m_warning_listener_sp = Listener::MakeListener("warning-listener");
    m_warning_listener_sp->StartListeningForEvents(
        &m_debugger_sp->GetBroadcaster(), lldb::eBroadcastBitWarning);
  }

  void TearDown() override {
    m_cpu_sp.reset();
    m_gpu_sp.reset();
    Debugger::Destroy(m_debugger_sp);
    TargetGroupTest::TearDown();
  }

  void HandleCommand(const char *command) {
    CommandReturnObject result(/*colors=*/false);
    EXPECT_TRUE(m_debugger_sp->GetCommandInterpreter().HandleCommand(
        command, eLazyBoolNo, result))
        << command;
  }

  /// Pull events off the test's listener, which delivers them, until
  /// \p process is stopped for its consumers.
  void PullEventsUntilStopped(GroupMemberProcess &process) {
    while (process.GetPublicState() != eStateStopped) {
      EventSP event_sp;
      ASSERT_TRUE(m_listener_sp->GetEvent(event_sp, std::chrono::seconds(10)));
    }
  }

  /// The message of the next warning, or an empty string.
  std::string GetWarning() {
    EventSP event_sp;
    if (!m_warning_listener_sp->GetEvent(event_sp, std::chrono::seconds(0)))
      return {};
    const DiagnosticEventData *data =
        DiagnosticEventData::GetEventDataFromEvent(event_sp.get());
    return data ? data->GetMessage() : std::string();
  }

  /// Wait for up to ten seconds until \p predicate is true.
  static bool WaitFor(llvm::function_ref<bool()> predicate) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!predicate()) {
      if (std::chrono::steady_clock::now() > deadline)
        return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
  }

  static void SetInterruptTimeout(Process &process, const char *seconds) {
    ASSERT_TRUE(process
                    .SetPropertyValue(nullptr, eVarSetOperationAssign,
                                      "interrupt-timeout", seconds)
                    .Success());
  }

  /// Give up after a second on a process that does not stop, and on a group
  /// that is busy. The fake processes never answer an interrupt.
  void UseShortInterruptTimeout() {
    SetInterruptTimeout(*m_cpu_sp, "1");
    SetInterruptTimeout(*m_gpu_sp, "1");
  }

  /// Add another accelerator, which is stopped, to the group.
  std::shared_ptr<GroupMemberProcess> AddAccelerator() {
    TargetSP target_sp = CreateTarget(*m_debugger_sp);
    auto process_sp = std::make_shared<GroupMemberProcess>(
        target_sp, m_listener_sp, m_resume_log);
    target_sp->SetProcessSP(process_sp);
    auto group_sp =
        m_cpu_target_sp
            ->GetFirstTargetGroupOfType<TargetGroupCPUAndAccelerators>();
    EXPECT_THAT_ERROR(
        group_sp->AddTarget(target_sp, TargetGroup::Role::Accelerator),
        llvm::Succeeded());
    return process_sp;
  }

  static bool IsHijacked(Process &process) {
    return process.IsHijackedForEvent(Process::eBroadcastBitStateChanged);
  }

  /// Wait until the group has hijacked the events of \p process to stop it.
  static bool WaitUntilHijacked(Process &process) {
    return WaitFor([&] { return IsHijacked(process); });
  }

  /// Give the accelerator, which runs with the group, one thread for each of
  /// \p signals. Then stop the CPU, and answer the group's interrupt with a
  /// stop of the accelerator in which each thread reports its signal.
  void InterruptAcceleratorThreads(std::vector<const char *> signals,
                                   std::vector<ThreadSP> &threads) {
    ASSERT_TRUE(m_cpu_sp->Resume().Success());
    for (const char *signal : signals) {
      auto thread_sp =
          std::make_shared<GroupMemberThread>(*m_gpu_sp, threads.size() + 1);
      thread_sp->stop_signal =
          m_gpu_sp->GetUnixSignals()->GetSignalNumberFromName(signal);
      ASSERT_NE(LLDB_INVALID_SIGNAL_NUMBER, thread_sp->stop_signal);
      m_gpu_sp->GetThreadList().AddThread(thread_sp);
      threads.push_back(thread_sp);
    }
    m_cpu_sp->DeliverStop();
    std::thread event_thread([this] { PullEventsUntilStopped(*m_cpu_sp); });
    const bool is_hijacked = WaitUntilHijacked(*m_gpu_sp);
    m_gpu_sp->DeliverStop(/*interrupted=*/true);
    event_thread.join();
    ASSERT_TRUE(is_hijacked);
  }

  static bool WaitForPublicState(GroupMemberProcess &process, StateType state) {
    return WaitFor([&] { return process.GetPublicState() == state; });
  }

  /// Call \p resume until the group does not refuse it for an operation in
  /// progress. The group resume of another thread is one for a moment after
  /// its processes run.
  static Status ResumeAfterOperation(llvm::function_ref<Status()> resume) {
    Status error;
    WaitFor([&] {
      error = resume();
      return !llvm::StringRef(error.AsCString())
                  .starts_with("cannot resume while the target group is ");
    });
    return error;
  }

  DebuggerSP m_debugger_sp;
  TargetSP m_cpu_target_sp;
  TargetSP m_gpu_target_sp;
  ListenerSP m_listener_sp;
  ListenerSP m_warning_listener_sp;
  std::vector<GroupMemberProcess *> m_resume_log;
  std::shared_ptr<GroupMemberProcess> m_cpu_sp;
  std::shared_ptr<GroupMemberProcess> m_gpu_sp;
};

} // namespace

TEST_F(TargetGroupTest, StoresTargetRoles) {
  DebuggerSP debugger_sp = Debugger::CreateInstance();
  ASSERT_TRUE(debugger_sp);

  TargetSP cpu_target_sp = CreateTarget(*debugger_sp);
  TargetSP accelerator_target_sp = CreateTarget(*debugger_sp);
  ASSERT_TRUE(cpu_target_sp);
  ASSERT_TRUE(accelerator_target_sp);

  TargetGroupList &groups = debugger_sp->GetTargetGroupList();
  TargetGroupSP group_sp =
      groups.CreateTargetGroup("CPU and accelerator targets");
  ASSERT_TRUE(group_sp);
  EXPECT_EQ("CPU and accelerator targets", group_sp->GetDescription());

  EXPECT_THAT_ERROR(group_sp->AddTarget(cpu_target_sp, TargetGroup::Role::CPU),
                    llvm::Succeeded());
  EXPECT_THAT_ERROR(group_sp->AddTarget(accelerator_target_sp,
                                        TargetGroup::Role::Accelerator),
                    llvm::Succeeded());

  EXPECT_EQ(std::optional(TargetGroup::Role::CPU),
            group_sp->GetRole(cpu_target_sp));
  EXPECT_EQ(std::optional(TargetGroup::Role::Accelerator),
            group_sp->GetRole(accelerator_target_sp));
  EXPECT_EQ(std::vector<TargetSP>{cpu_target_sp},
            group_sp->GetTargets(TargetGroup::Role::CPU));
  EXPECT_EQ(std::vector<TargetSP>{accelerator_target_sp},
            group_sp->GetTargets(TargetGroup::Role::Accelerator));
  EXPECT_EQ(2U, group_sp->GetTargets().size());

  EXPECT_THAT_ERROR(group_sp->AddTarget(cpu_target_sp, TargetGroup::Role::CPU),
                    llvm::Succeeded());
  EXPECT_THAT_ERROR(
      group_sp->AddTarget(cpu_target_sp, TargetGroup::Role::Accelerator),
      llvm::FailedWithMessage(
          "target is already in the group with a different role"));
  EXPECT_EQ(std::optional(TargetGroup::Role::CPU),
            group_sp->GetRole(cpu_target_sp));
  EXPECT_EQ(1U, group_sp->GetTargets(TargetGroup::Role::CPU).size());
  EXPECT_EQ(1U, group_sp->GetTargets(TargetGroup::Role::Accelerator).size());

  ASSERT_EQ(1U, cpu_target_sp->GetTargetGroups().size());
  EXPECT_EQ(group_sp, cpu_target_sp->GetTargetGroups().front());
  EXPECT_EQ(std::vector<TargetGroupSP>{group_sp}, groups.GetGroups());
}

TEST_F(TargetGroupTest, CPUAndAcceleratorsValidatesTargetMembership) {
  DebuggerSP debugger_sp = Debugger::CreateInstance();
  ASSERT_TRUE(debugger_sp);

  TargetSP cpu_target_sp = CreateTarget(*debugger_sp);
  TargetSP second_cpu_target_sp = CreateTarget(*debugger_sp);
  TargetSP first_accelerator_target_sp = CreateTarget(*debugger_sp);
  TargetSP second_accelerator_target_sp = CreateTarget(*debugger_sp);
  ASSERT_TRUE(cpu_target_sp);
  ASSERT_TRUE(second_cpu_target_sp);
  ASSERT_TRUE(first_accelerator_target_sp);
  ASSERT_TRUE(second_accelerator_target_sp);

  TargetGroupList &groups = debugger_sp->GetTargetGroupList();
  TargetGroupSP unrelated_group_sp =
      groups.CreateTargetGroup("unrelated CPU group");
  ASSERT_TRUE(unrelated_group_sp);
  EXPECT_FALSE(
      llvm::isa<TargetGroupCPUAndAccelerators>(unrelated_group_sp.get()));
  EXPECT_THAT_ERROR(
      unrelated_group_sp->AddTarget(cpu_target_sp, TargetGroup::Role::CPU),
      llvm::Succeeded());
  EXPECT_THAT_ERROR(unrelated_group_sp->AddTarget(second_cpu_target_sp,
                                                  TargetGroup::Role::CPU),
                    llvm::Succeeded());

  EXPECT_FALSE(
      cpu_target_sp
          ->GetFirstTargetGroupOfType<TargetGroupCPUAndAccelerators>());

  auto group_sp = groups.CreateTargetGroup<TargetGroupCPUAndAccelerators>(
      "CPU and accelerator targets");
  ASSERT_TRUE(group_sp);
  EXPECT_TRUE(llvm::isa<TargetGroupCPUAndAccelerators>(group_sp.get()));
  EXPECT_FALSE(group_sp->GetCPUTarget());

  EXPECT_THAT_ERROR(
      group_sp->AddTarget(first_accelerator_target_sp,
                          TargetGroup::Role::Accelerator),
      llvm::FailedWithMessage(
          "the group must contain one CPU target before adding accelerators"));
  EXPECT_TRUE(group_sp->GetTargets().empty());
  EXPECT_TRUE(first_accelerator_target_sp->GetTargetGroups().empty());

  EXPECT_THAT_ERROR(group_sp->AddTarget(cpu_target_sp, TargetGroup::Role::CPU),
                    llvm::Succeeded());
  EXPECT_EQ(cpu_target_sp, group_sp->GetCPUTarget());
  EXPECT_EQ(group_sp,
            cpu_target_sp
                ->GetFirstTargetGroupOfType<TargetGroupCPUAndAccelerators>());
  EXPECT_EQ((std::vector<TargetGroupSP>{unrelated_group_sp, group_sp}),
            cpu_target_sp->GetTargetGroups());
  EXPECT_THAT_ERROR(
      group_sp->AddTarget(second_cpu_target_sp, TargetGroup::Role::CPU),
      llvm::FailedWithMessage(
          "the CPU target must be the first target in the group"));
  EXPECT_EQ(std::vector<TargetGroupSP>{unrelated_group_sp},
            second_cpu_target_sp->GetTargetGroups());

  EXPECT_THAT_ERROR(group_sp->AddTarget(first_accelerator_target_sp,
                                        TargetGroup::Role::Accelerator),
                    llvm::Succeeded());
  EXPECT_THAT_ERROR(group_sp->AddTarget(second_accelerator_target_sp,
                                        TargetGroup::Role::Accelerator),
                    llvm::Succeeded());
  EXPECT_THAT_ERROR(group_sp->AddTarget(cpu_target_sp, TargetGroup::Role::CPU),
                    llvm::Succeeded());

  EXPECT_EQ(std::vector<TargetSP>{cpu_target_sp},
            group_sp->GetTargets(TargetGroup::Role::CPU));
  EXPECT_EQ((std::vector<TargetSP>{first_accelerator_target_sp,
                                   second_accelerator_target_sp}),
            group_sp->GetTargets(TargetGroup::Role::Accelerator));
}

TEST_F(TargetGroupTest, DeleteGroupReleasesDebuggerOwnership) {
  DebuggerSP debugger_sp = Debugger::CreateInstance();
  ASSERT_TRUE(debugger_sp);

  TargetSP target_sp = CreateTarget(*debugger_sp);
  ASSERT_TRUE(target_sp);
  TargetGroupList &groups = debugger_sp->GetTargetGroupList();
  TargetGroupSP group_sp = groups.CreateTargetGroup("related targets");
  EXPECT_THAT_ERROR(group_sp->AddTarget(target_sp, TargetGroup::Role::CPU),
                    llvm::Succeeded());

  EXPECT_TRUE(groups.DeleteTargetGroup(group_sp));
  EXPECT_TRUE(groups.GetGroups().empty());
  ASSERT_EQ(1U, target_sp->GetTargetGroups().size());
  EXPECT_EQ(group_sp, target_sp->GetTargetGroups().front());

  TargetGroupWP group_wp = group_sp;
  group_sp.reset();
  EXPECT_FALSE(group_wp.expired());
  ASSERT_EQ(1U, target_sp->GetTargetGroups().size());
  group_sp = target_sp->GetTargetGroups().front();
  EXPECT_TRUE(group_sp->RemoveTarget(target_sp));
  group_sp.reset();
  EXPECT_TRUE(group_wp.expired());
  EXPECT_TRUE(target_sp->GetTargetGroups().empty());
}

TEST_F(TargetGroupTest, TargetDestructionRemovesEveryMembership) {
  DebuggerSP debugger_sp = Debugger::CreateInstance();
  ASSERT_TRUE(debugger_sp);

  TargetSP target_sp = CreateTarget(*debugger_sp);
  TargetSP survivor_sp = CreateTarget(*debugger_sp);
  ASSERT_TRUE(target_sp);
  ASSERT_TRUE(survivor_sp);
  TargetGroupList &groups = debugger_sp->GetTargetGroupList();
  TargetGroupSP first_group_sp = groups.CreateTargetGroup("first group");
  TargetGroupSP second_group_sp = groups.CreateTargetGroup("second group");
  EXPECT_THAT_ERROR(
      first_group_sp->AddTarget(target_sp, TargetGroup::Role::CPU),
      llvm::Succeeded());
  EXPECT_THAT_ERROR(
      second_group_sp->AddTarget(target_sp, TargetGroup::Role::Accelerator),
      llvm::Succeeded());
  EXPECT_THAT_ERROR(
      second_group_sp->AddTarget(survivor_sp, TargetGroup::Role::CPU),
      llvm::Succeeded());

  target_sp->Destroy();

  EXPECT_TRUE(target_sp->GetTargetGroups().empty());
  EXPECT_EQ(std::vector<TargetGroupSP>{second_group_sp}, groups.GetGroups());
  EXPECT_EQ(std::nullopt, first_group_sp->GetRole(target_sp));
  EXPECT_EQ(std::nullopt, second_group_sp->GetRole(target_sp));
  EXPECT_EQ(std::optional(TargetGroup::Role::CPU),
            second_group_sp->GetRole(survivor_sp));

  survivor_sp->Destroy();
  EXPECT_TRUE(groups.GetGroups().empty());
}

TEST_F(TargetGroupTest, RejectsTargetFromAnotherDebugger) {
  DebuggerSP group_debugger_sp = Debugger::CreateInstance();
  DebuggerSP target_debugger_sp = Debugger::CreateInstance();
  ASSERT_TRUE(group_debugger_sp);
  ASSERT_TRUE(target_debugger_sp);

  TargetSP target_sp = CreateTarget(*target_debugger_sp);
  ASSERT_TRUE(target_sp);
  TargetGroupSP group_sp =
      group_debugger_sp->GetTargetGroupList().CreateTargetGroup(
          "related targets");
  ASSERT_TRUE(group_sp);

  EXPECT_THAT_ERROR(
      group_sp->AddTarget(target_sp, TargetGroup::Role::CPU),
      llvm::FailedWithMessage("target belongs to a different debugger"));
  EXPECT_TRUE(group_sp->GetTargets().empty());
  EXPECT_TRUE(target_sp->GetTargetGroups().empty());
}

TEST_F(TargetGroupTest, RejectsInvalidTarget) {
  DebuggerSP debugger_sp = Debugger::CreateInstance();
  ASSERT_TRUE(debugger_sp);

  TargetSP target_sp = CreateTarget(*debugger_sp);
  ASSERT_TRUE(target_sp);
  TargetGroupSP group_sp =
      debugger_sp->GetTargetGroupList().CreateTargetGroup("related targets");
  ASSERT_TRUE(group_sp);

  target_sp->Destroy();
  EXPECT_THAT_ERROR(group_sp->AddTarget(target_sp, TargetGroup::Role::CPU),
                    llvm::FailedWithMessage(
                        "cannot add an invalid target to a target group"));
  EXPECT_TRUE(group_sp->GetTargets().empty());
  EXPECT_TRUE(target_sp->GetTargetGroups().empty());
}

TEST_F(TargetGroupTest, ListsNoTargetGroups) {
  DebuggerSP debugger_sp = Debugger::CreateInstance();
  ASSERT_TRUE(debugger_sp);

  CommandReturnObject result(/*colors=*/false);
  EXPECT_TRUE(debugger_sp->GetCommandInterpreter().HandleCommand(
      "target groups list", eLazyBoolNo, result));
  EXPECT_TRUE(result.Succeeded());
  EXPECT_TRUE(result.GetErrorString().empty());
  EXPECT_EQ("No target groups.\n", result.GetOutputString());
}

TEST_F(TargetGroupTest, ListsTargetGroupsAndMembers) {
  DebuggerSP debugger_sp = Debugger::CreateInstance();
  ASSERT_TRUE(debugger_sp);

  TargetSP cpu_target_sp = CreateTarget(*debugger_sp);
  TargetSP accelerator_target_sp = CreateTarget(*debugger_sp);
  ASSERT_TRUE(cpu_target_sp);
  ASSERT_TRUE(accelerator_target_sp);

  TargetGroupSP group_sp = debugger_sp->GetTargetGroupList().CreateTargetGroup(
      "CPU and accelerator targets");
  ASSERT_TRUE(group_sp);
  EXPECT_THAT_ERROR(group_sp->AddTarget(cpu_target_sp, TargetGroup::Role::CPU),
                    llvm::Succeeded());
  EXPECT_THAT_ERROR(group_sp->AddTarget(accelerator_target_sp,
                                        TargetGroup::Role::Accelerator),
                    llvm::Succeeded());

  CommandReturnObject result(/*colors=*/false);
  EXPECT_TRUE(debugger_sp->GetCommandInterpreter().HandleCommand(
      "target groups list", eLazyBoolNo, result));
  EXPECT_TRUE(result.Succeeded());
  EXPECT_TRUE(result.GetErrorString().empty());
  EXPECT_EQ("group #0: CPU and accelerator targets\n"
            "  target #0: CPU\n"
            "  target #1: accelerator\n",
            result.GetOutputString());
}

TEST_F(TargetGroupTest, FiltersTargetGroups) {
  DebuggerSP debugger_sp = Debugger::CreateInstance();
  ASSERT_TRUE(debugger_sp);

  TargetSP first_target_sp = CreateTarget(*debugger_sp);
  TargetSP second_target_sp = CreateTarget(*debugger_sp);
  ASSERT_TRUE(first_target_sp);
  ASSERT_TRUE(second_target_sp);

  TargetGroupList &groups = debugger_sp->GetTargetGroupList();
  TargetGroupSP first_group_sp = groups.CreateTargetGroup("first group");
  TargetGroupSP second_group_sp = groups.CreateTargetGroup("second group");
  ASSERT_TRUE(first_group_sp);
  ASSERT_TRUE(second_group_sp);
  EXPECT_THAT_ERROR(
      first_group_sp->AddTarget(first_target_sp, TargetGroup::Role::CPU),
      llvm::Succeeded());
  EXPECT_THAT_ERROR(second_group_sp->AddTarget(second_target_sp,
                                               TargetGroup::Role::Accelerator),
                    llvm::Succeeded());

  {
    CommandReturnObject result(/*colors=*/false);
    EXPECT_TRUE(debugger_sp->GetCommandInterpreter().HandleCommand(
        "target groups list 1", eLazyBoolNo, result));
    EXPECT_TRUE(result.Succeeded());
    EXPECT_TRUE(result.GetErrorString().empty());
    EXPECT_EQ("group #1: second group\n"
              "  target #1: accelerator\n",
              result.GetOutputString());
  }

  {
    CommandReturnObject result(/*colors=*/false);
    EXPECT_TRUE(debugger_sp->GetCommandInterpreter().HandleCommand(
        "target groups list --target 0", eLazyBoolNo, result));
    EXPECT_TRUE(result.Succeeded());
    EXPECT_TRUE(result.GetErrorString().empty());
    EXPECT_EQ("group #0: first group\n"
              "  target #0: CPU\n",
              result.GetOutputString());
  }

  {
    CommandReturnObject result(/*colors=*/false);
    EXPECT_TRUE(debugger_sp->GetCommandInterpreter().HandleCommand(
        "target groups list 1 --target 0", eLazyBoolNo, result));
    EXPECT_TRUE(result.Succeeded());
    EXPECT_TRUE(result.GetErrorString().empty());
    EXPECT_EQ("No matching target groups.\n", result.GetOutputString());
  }
}

TEST_F(TargetGroupRunControlTest, ResumesAcceleratorsFirst) {
  // Whichever process is resumed, the accelerator resumes before the CPU.
  EXPECT_TRUE(m_cpu_sp->Resume().Success());
  ASSERT_EQ(2u, m_resume_log.size());
  EXPECT_EQ(m_gpu_sp.get(), m_resume_log[0]);
  EXPECT_EQ(m_cpu_sp.get(), m_resume_log[1]);

  // Nothing is added to the resume of a process that runs already.
  EXPECT_TRUE(m_cpu_sp->Resume().Fail());
  EXPECT_EQ(2u, m_resume_log.size());
}

TEST_F(TargetGroupRunControlTest, ResumeIsRefusedDuringAResume) {
  // Hold the group's resume in the accelerator, which resumes first.
  std::promise<void> gate;
  m_gpu_sp->resume_gate = gate.get_future().share();
  std::thread resume_thread(
      [this] { EXPECT_TRUE(m_cpu_sp->Resume().Success()); });
  ASSERT_TRUE(WaitFor([&] { return m_gpu_sp->in_resume.load(); }));

  Status error = m_cpu_sp->Resume();
  EXPECT_STREQ(
      "cannot resume while the target group is stopping or resuming its "
      "targets",
      error.AsCString());

  gate.set_value();
  resume_thread.join();
  ASSERT_EQ(2u, m_resume_log.size());
  EXPECT_EQ(m_gpu_sp.get(), m_resume_log[0]);
  EXPECT_EQ(m_cpu_sp.get(), m_resume_log[1]);
}

TEST_F(TargetGroupRunControlTest, ResumeFromACallbackIsRefusedDuringAResume) {
  // The group's resume of the accelerator runs a callback, on the thread of
  // the group's resume, that resumes the CPU.
  struct Callback {
    Process &process;
    Status error;
  } callback{*m_cpu_sp, Status()};
  m_gpu_sp->AddPreResumeAction(
      [](void *baton) {
        auto *callback = static_cast<Callback *>(baton);
        callback->error = callback->process.Resume();
        return true;
      },
      &callback);
  EXPECT_TRUE(m_cpu_sp->Resume().Success());

  // Only the group's own resume of each process went through.
  EXPECT_TRUE(llvm::StringRef(callback.error.AsCString())
                  .starts_with("cannot resume while the target group is "));
  ASSERT_EQ(2u, m_resume_log.size());
  EXPECT_EQ(m_gpu_sp.get(), m_resume_log[0]);
  EXPECT_EQ(m_cpu_sp.get(), m_resume_log[1]);
}

TEST_F(TargetGroupRunControlTest, StopStopsPeersAndRefusesAResume) {
  ASSERT_TRUE(m_cpu_sp->Resume().Success());
  m_debugger_sp->GetTargetList().SetSelectedTarget(m_gpu_target_sp);

  // Deliver the CPU's stop on another thread. It stops the accelerator from
  // there, and waits for it.
  m_cpu_sp->DeliverStop();
  std::thread event_thread([this] { PullEventsUntilStopped(*m_cpu_sp); });
  ASSERT_TRUE(WaitUntilHijacked(*m_gpu_sp));

  // The CPU has stopped, but the group has not: no resume yet.
  Status error = m_cpu_sp->Resume();
  EXPECT_STREQ(
      "cannot resume while the target group is stopping or resuming its "
      "targets",
      error.AsCString());
  EXPECT_EQ(2u, m_resume_log.size());

  m_gpu_sp->DeliverStop(/*interrupted=*/true);
  event_thread.join();
  EXPECT_EQ(eStateStopped, m_gpu_sp->GetPublicState());
  EXPECT_EQ("", GetWarning());
  // The target that stopped the group is selected.
  EXPECT_EQ(m_cpu_target_sp,
            m_debugger_sp->GetTargetList().GetSelectedTarget());

  // Now the group resumes.
  EXPECT_TRUE(m_cpu_sp->Resume().Success());
  EXPECT_EQ(4u, m_resume_log.size());
}

TEST_F(TargetGroupRunControlTest, InterruptedPeerShowsATargetSync) {
  // The interrupt stops every thread of the accelerator with a signal.
  std::vector<ThreadSP> threads;
  InterruptAcceleratorThreads({"SIGSTOP", "SIGSTOP"}, threads);
  ASSERT_EQ(2u, threads.size());
  for (const ThreadSP &thread_sp : threads) {
    StopInfoSP stop_info_sp = thread_sp->GetStopInfo();
    ASSERT_TRUE(stop_info_sp);
    EXPECT_EQ(eStopReasonTargetSync, stop_info_sp->GetStopReason());
    EXPECT_STREQ("target sync with target #0", stop_info_sp->GetDescription());
  }
}

TEST_F(TargetGroupRunControlTest, PeerThatStopsForItselfShowsItsOwnStop) {
  // A thread of the accelerator receives a signal of its own at the moment of
  // the interrupt.
  std::vector<ThreadSP> threads;
  InterruptAcceleratorThreads({"SIGSTOP", "SIGSEGV"}, threads);
  ASSERT_EQ(2u, threads.size());
  for (const ThreadSP &thread_sp : threads)
    EXPECT_EQ(eStopReasonSignal, thread_sp->GetStopReason());
  EXPECT_EQ(eStateStopped, m_gpu_sp->GetPublicState());
}

TEST_F(TargetGroupRunControlTest, StopTimesOut) {
  UseShortInterruptTimeout();
  ASSERT_TRUE(m_gpu_sp->Resume().Success());

  // The CPU never answers the interrupt. The accelerator's stop is delivered
  // after the timeout, with a warning.
  m_gpu_sp->DeliverStop();
  const auto start = std::chrono::steady_clock::now();
  PullEventsUntilStopped(*m_gpu_sp);
  const auto elapsed = std::chrono::steady_clock::now() - start;
  EXPECT_GE(elapsed, std::chrono::seconds(1));
  EXPECT_LT(elapsed, std::chrono::seconds(5));
  EXPECT_EQ("target #0 did not stop with its target group within 1 seconds",
            GetWarning());
  EXPECT_EQ(eStateRunning, m_cpu_sp->GetPublicState());

  // The group is not left busy: the stopped accelerator resumes.
  EXPECT_TRUE(m_gpu_sp->Resume().Success());
  EXPECT_EQ(3u, m_resume_log.size());
}

TEST_F(TargetGroupRunControlTest, StopWaitsForEveryPeerAtTheSameTime) {
  // Four accelerators that never answer the interrupt take as long as one.
  UseShortInterruptTimeout();
  std::vector<std::shared_ptr<GroupMemberProcess>> accelerators;
  for (int i = 0; i < 3; ++i) {
    accelerators.push_back(AddAccelerator());
    SetInterruptTimeout(*accelerators.back(), "1");
  }
  ASSERT_TRUE(m_cpu_sp->Resume().Success());
  ASSERT_EQ(5u, m_resume_log.size());

  m_cpu_sp->DeliverStop();
  const auto start = std::chrono::steady_clock::now();
  PullEventsUntilStopped(*m_cpu_sp);
  const auto elapsed = std::chrono::steady_clock::now() - start;
  EXPECT_GE(elapsed, std::chrono::seconds(1));
  EXPECT_LT(elapsed, std::chrono::seconds(4));

  // Each of them is reported, and still runs.
  std::vector<std::string> warnings = {GetWarning(), GetWarning(), GetWarning(),
                                       GetWarning()};
  llvm::sort(warnings);
  EXPECT_EQ((std::vector<std::string>{
                "target #1 did not stop with its target group within 1 seconds",
                "target #2 did not stop with its target group within 1 seconds",
                "target #3 did not stop with its target group within 1 seconds",
                "target #4 did not stop with its target group within 1 "
                "seconds"}),
            warnings);
  EXPECT_EQ("", GetWarning());
  EXPECT_EQ(eStateRunning, m_gpu_sp->GetPublicState());
  for (const auto &accelerator_sp : accelerators) {
    EXPECT_EQ(eStateRunning, accelerator_sp->GetPublicState());
    EXPECT_FALSE(IsHijacked(*accelerator_sp));
  }
}

TEST_F(TargetGroupRunControlTest, StopStopsTheCPUBeforeTheAccelerators) {
  std::shared_ptr<GroupMemberProcess> second_gpu_sp = AddAccelerator();
  ASSERT_TRUE(m_cpu_sp->Resume().Success());

  // An accelerator stops. The group goes for the CPU, and leaves the other
  // accelerator alone until the CPU has stopped.
  m_gpu_sp->DeliverStop();
  std::thread event_thread([this] { PullEventsUntilStopped(*m_gpu_sp); });
  const bool cpu_hijacked = WaitUntilHijacked(*m_cpu_sp);
  const bool second_left_alone = !IsHijacked(*second_gpu_sp);
  m_cpu_sp->DeliverStop(/*interrupted=*/true);
  const bool second_hijacked = WaitUntilHijacked(*second_gpu_sp);
  const bool cpu_stopped = m_cpu_sp->GetPublicState() == eStateStopped;
  second_gpu_sp->DeliverStop(/*interrupted=*/true);
  event_thread.join();

  ASSERT_TRUE(cpu_hijacked);
  EXPECT_TRUE(second_left_alone);
  ASSERT_TRUE(second_hijacked);
  EXPECT_TRUE(cpu_stopped);
  EXPECT_EQ(eStateStopped, second_gpu_sp->GetPublicState());
  EXPECT_EQ("", GetWarning());
}

TEST_F(TargetGroupRunControlTest, FailedResumeStopsPeersAgain) {
  // The CPU's resume fails after the accelerator has resumed.
  m_cpu_sp->AddPreResumeAction([](void *) { return false; }, nullptr);
  std::thread resume_thread([this] { EXPECT_TRUE(m_cpu_sp->Resume().Fail()); });
  ASSERT_TRUE(WaitUntilHijacked(*m_gpu_sp));
  m_gpu_sp->DeliverStop(/*interrupted=*/true);
  resume_thread.join();

  ASSERT_EQ(1u, m_resume_log.size());
  EXPECT_EQ(m_gpu_sp.get(), m_resume_log[0]);
  EXPECT_EQ(eStateStopped, m_cpu_sp->GetPublicState());
  EXPECT_EQ(eStateStopped, m_gpu_sp->GetPublicState());
  EXPECT_EQ("", GetWarning());
}

TEST_F(TargetGroupRunControlTest, SynchronousResumeReturnsAtTheGroupStop) {
  // The accelerator stops while a synchronous resume waits for the CPU. The
  // resuming thread delivers that stop, and stops the CPU for it.
  Status error;
  std::thread resume_thread(
      [&] { error = m_cpu_sp->ResumeSynchronous(/*stream=*/nullptr); });
  ASSERT_TRUE(WaitForPublicState(*m_cpu_sp, eStateRunning));
  m_gpu_sp->DeliverStop();
  ASSERT_TRUE(WaitForPublicState(*m_gpu_sp, eStateStopped));
  m_cpu_sp->DeliverStop(/*interrupted=*/true);
  resume_thread.join();

  EXPECT_TRUE(error.Success()) << error.AsCString();
  EXPECT_EQ(eStateStopped, m_cpu_sp->GetPublicState());
  EXPECT_EQ(eStateStopped, m_gpu_sp->GetPublicState());
  EXPECT_EQ("", GetWarning());
  EXPECT_FALSE(IsHijacked(*m_cpu_sp));
  EXPECT_FALSE(IsHijacked(*m_gpu_sp));
}

TEST_F(TargetGroupRunControlTest, SynchronousResumeFailsWhenTheStopTimesOut) {
  // The accelerator stops, and the CPU that the resume waits for never
  // answers the interrupt.
  UseShortInterruptTimeout();
  Status error;
  std::thread resume_thread(
      [&] { error = m_cpu_sp->ResumeSynchronous(/*stream=*/nullptr); });
  ASSERT_TRUE(WaitForPublicState(*m_cpu_sp, eStateRunning));
  m_gpu_sp->DeliverStop();
  resume_thread.join();

  EXPECT_STREQ("process not in stopped state after synchronous resume: running",
               error.AsCString());
  EXPECT_EQ("target #0 did not stop with its target group within 1 seconds",
            GetWarning());
  EXPECT_EQ(eStateStopped, m_gpu_sp->GetPublicState());
  EXPECT_FALSE(IsHijacked(*m_cpu_sp));
}

TEST_F(TargetGroupRunControlTest, OneSynchronousResumeAtATime) {
  // The accelerator fails to resume, so it is stopped while a synchronous
  // resume waits for the CPU.
  m_gpu_sp->AddPreResumeAction([](void *) { return false; }, nullptr);
  Status error;
  std::thread resume_thread(
      [&] { error = m_cpu_sp->ResumeSynchronous(/*stream=*/nullptr); });
  ASSERT_TRUE(WaitForPublicState(*m_cpu_sp, eStateRunning));

  // The group is in that resume until the CPU stops.
  Status refused = ResumeAfterOperation(
      [&] { return m_gpu_sp->ResumeSynchronous(/*stream=*/nullptr); });
  EXPECT_STREQ(
      "cannot resume while the target group is stopping or resuming its "
      "targets",
      refused.AsCString());
  EXPECT_EQ(1u, m_resume_log.size());

  // A resume from a callback that the waiting thread runs, as a scripted
  // stop hook can, is left to the process.
  std::optional<Status> nested_status = Status::FromErrorString("not called");
  m_cpu_sp->on_public_stop = [&] {
    nested_status = TargetGroupWithRunControl::ResumeSynchronous(
        *m_gpu_sp, /*stream=*/nullptr);
  };
  m_cpu_sp->DeliverStop();
  resume_thread.join();
  m_cpu_sp->on_public_stop = nullptr;
  EXPECT_FALSE(nested_status.has_value());
  EXPECT_TRUE(error.Success()) << error.AsCString();
  EXPECT_TRUE(llvm::StringRef(GetWarning())
                  .starts_with("failed to resume target #1 with its target "
                               "group: "));

  // Now the group resumes again.
  std::thread second_resume_thread(
      [&] { error = m_gpu_sp->ResumeSynchronous(/*stream=*/nullptr); });
  ASSERT_TRUE(WaitForPublicState(*m_gpu_sp, eStateRunning));
  m_gpu_sp->DeliverStop();
  ASSERT_TRUE(WaitForPublicState(*m_gpu_sp, eStateStopped));
  m_cpu_sp->DeliverStop(/*interrupted=*/true);
  second_resume_thread.join();
  EXPECT_TRUE(error.Success()) << error.AsCString();
  EXPECT_EQ(3u, m_resume_log.size());
}
