"""
Test group all-stop between the native process and the mock GPU: with
target.group-stop-peers on, a public stop of either process stops the other
one for eStopReasonTargetSync, and resuming either resumes both.
"""

import os
import threading
import time

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *
from lldbsuite.test import lldbutil
from lldbsuite.test.tools.gpu.gpu_testcase import GpuTestCaseBase

MODE_BREAKPOINT = 0
MODE_GPU_STOPS = 1
MODE_SPIN = 2
MODE_FALSE_CONDITION = 3
MODE_WAIT = 4


class TestMockGPUGroupRunControl(GpuTestCaseBase):
    NO_DEBUG_INFO_TESTCASE = True

    def set_plugin_env(self, name, value="1"):
        """Set an environment variable the mock GPU plug-in reads for this
        test. lldb-server inherits it from this process."""
        os.environ[name] = value
        self.addTearDownHook(lambda: os.environ.pop(name, None))

    def run_to_host_breakpoint(self, mode, group_stop_peers=True):
        """Run to the first host_breakpoint() with g_mode set to mode. lldb
        waits for the GPU's connect stop, as it does for AMDGPU."""
        self.set_plugin_env("LLDB_MOCK_GPU_SYNCHRONOUS_CONNECT")
        self.build()
        if group_stop_peers:
            self.runCmd("settings set target.group-stop-peers true")
            self.addTearDownHook(
                lambda: self.runCmd("settings clear target.group-stop-peers")
            )
        target, process, thread, bkpt = lldbutil.run_to_name_breakpoint(
            self, "host_breakpoint"
        )
        self.assertTrue(self.gpu_target, "the plug-in connected its GPU target")
        self.set_global(target, "g_mode", mode)
        return target, process, thread, bkpt

    def pull_events_until(self, done, timeout=10):
        """Pull events off the debugger's listener until done() is true."""
        listener = self.dbg.GetListener()
        event = lldb.SBEvent()
        while not done():
            if not listener.WaitForEvent(timeout, event):
                self.fail("timed out pulling events")

    def pull_stops(self, processes, timeout=30):
        """Pull events off the debugger's listener until each of processes
        has delivered a stop that was not restarted."""
        listener = self.dbg.GetListener()
        event = lldb.SBEvent()
        waiting = {process.GetUniqueID() for process in processes}
        while waiting:
            self.assertTrue(
                listener.WaitForEvent(timeout, event), "timed out pulling stops"
            )
            state = lldb.SBProcess.GetStateFromEvent(event)
            restarted = lldb.SBProcess.GetRestartedFromEvent(event)
            if state == lldb.eStateStopped and not restarted:
                process = lldb.SBProcess.GetProcessFromEvent(event)
                waiting.discard(process.GetUniqueID())

    def continue_async(self, process, gpu_process):
        """Continue the host in asynchronous mode, and pull events until both
        processes run."""
        self.dbg.SetAsync(True)
        self.addTearDownHook(lambda: self.dbg.SetAsync(False))
        self.assertSuccess(process.Continue())
        self.pull_events_until(
            lambda: process.GetState() == lldb.eStateRunning
            and gpu_process.GetState() == lldb.eStateRunning
        )

    def continue_to_group_stop(self, process, gpu_process):
        """Continue the host in asynchronous mode, and pull events until both
        processes have stopped."""
        self.dbg.SetAsync(True)
        self.addTearDownHook(lambda: self.dbg.SetAsync(False))
        self.assertSuccess(process.Continue())
        self.pull_stops([process, gpu_process])

    def set_global(self, target, name, value):
        error = lldb.SBError()
        target.FindFirstGlobalVariable(name).SetValueFromCString(str(value), error)
        self.assertSuccess(error)

    def assert_target_sync(self, process, initiator):
        """Check that the process is stopped and its first TargetSync thread
        names the expected initiator."""
        self.assertState(process.GetState(), lldb.eStateStopped)
        synced = [
            t
            for t in process.threads
            if t.GetStopReason() == lldb.eStopReasonTargetSync
        ]
        self.assertTrue(synced, "a thread stopped for the group stop")
        self.assertEqual(
            synced[0].GetStopDescription(256),
            "target sync with target #%d" % self.dbg.GetIndexOfTarget(initiator),
        )

    def test_gpu_stop_stops_the_host(self):
        """The GPU stopping on its own stops the host for eStopReasonTargetSync
        with the GPU target, and selects the GPU target."""
        target, process, thread, _ = self.run_to_host_breakpoint(MODE_GPU_STOPS)
        gpu_target = self.gpu_target
        gpu_process = self.gpu_process

        self.continue_to_group_stop(process, gpu_process)
        self.assert_target_sync(process, gpu_target)
        gpu_thread = gpu_process.GetThreadAtIndex(0)
        self.assertStopReason(gpu_thread.GetStopReason(), lldb.eStopReasonException)
        self.assertEqual(gpu_thread.GetStopDescription(256), "mock GPU exception")
        self.assertEqual(self.dbg.GetSelectedTarget(), gpu_target)

    def test_gpu_stop_during_a_plain_synchronous_resume(self):
        """The GPU stopping while a synchronous resume of the host waits
        without the group, as one that started before the GPU connected does,
        stops the host for eStopReasonTargetSync, and that resume returns."""
        target, process, thread, _ = self.run_to_host_breakpoint(MODE_GPU_STOPS)
        gpu_process = self.gpu_process
        gpu_id = gpu_process.GetUniqueID()
        # The plug-in resumes the GPU, which stops once the host runs on.
        value = target.EvaluateExpression(
            "(int)(gpu_resume_and_wait_for_resume(), 123)"
        )
        self.assertEqual(value.GetValueAsSigned(), 123)

        # Without the group, the host's synchronous continue waits on its own.
        self.dbg.SetSelectedTarget(target)
        self.runCmd("settings set target.group-stop-peers false")
        # Drop the events of the run so far, so the next GPU stop is the new one.
        listener = self.dbg.GetListener()
        event = lldb.SBEvent()
        while listener.GetNextEvent(event):
            pass
        errors = []

        def deliver_gpu_stop_with_the_group():
            # The continue holds the target's API lock: use no API that takes
            # it. Turn the group on once the GPU's stop is queued, and then
            # deliver that stop, which stops the host.
            event = lldb.SBEvent()
            deadline = time.time() + 30
            while time.time() < deadline:
                if not listener.PeekAtNextEvent(event):
                    time.sleep(0.05)
                    continue
                state = lldb.SBProcess.GetStateFromEvent(event)
                is_gpu = (
                    lldb.SBProcess.GetProcessFromEvent(event).GetUniqueID() == gpu_id
                )
                if is_gpu and state == lldb.eStateStopped:
                    lldb.SBDebugger.SetInternalVariable(
                        "target.group-stop-peers", "true", self.dbg.GetInstanceName()
                    )
                    listener.GetNextEvent(event)
                    return
                listener.GetNextEvent(event)
            errors.append("the GPU did not stop")

        worker = threading.Thread(target=deliver_gpu_stop_with_the_group)
        worker.start()
        error = process.Continue()
        worker.join()
        self.assertEqual(errors, [])
        self.assertSuccess(error)
        self.assert_target_sync(process, self.gpu_target)
        self.assertState(gpu_process.GetState(), lldb.eStateStopped)
        gpu_thread = gpu_process.GetThreadAtIndex(0)
        self.assertStopReason(gpu_thread.GetStopReason(), lldb.eStopReasonException)

    def test_resume_is_refused_during_a_group_stop(self):
        """While a group stop waits for the GPU, which is slow to stop here,
        the host has stopped but cannot be resumed. It can once the group has
        stopped."""
        self.set_plugin_env("LLDB_MOCK_GPU_INTERRUPT_DELAY_MS", "5000")
        target, process, thread, _ = self.run_to_host_breakpoint(MODE_WAIT)
        gpu_process = self.gpu_process

        # Both run, and the host is on its way to its next breakpoint.
        self.continue_async(process, gpu_process)
        errors = []

        def resume_host_during_the_group_stop():
            # The host is stopped once its stop is being delivered, which is
            # where the group stop starts.
            deadline = time.time() + 30
            while process.GetState() != lldb.eStateStopped:
                if time.time() > deadline:
                    return
                time.sleep(0.05)
            time.sleep(1)
            errors.append(process.Continue())

        worker = threading.Thread(target=resume_host_during_the_group_stop)
        worker.start()
        # Pulling the host's stop stops the GPU, and waits for it.
        start = time.time()
        self.pull_stops([process, gpu_process])
        self.assertGreater(time.time() - start, 2)
        worker.join()
        self.assertEqual(len(errors), 1)
        self.assertFalse(errors[0].Success())
        self.assertEqual(
            errors[0].GetCString(),
            "cannot resume while the target group is stopping or resuming its "
            "targets",
        )
        self.assertStopReason(thread.GetStopReason(), lldb.eStopReasonBreakpoint)
        self.assert_target_sync(gpu_process, target)

        # The group has stopped: now it resumes, and stops at the host's next
        # breakpoint.
        gpu_stop_id = gpu_process.GetStopID()
        self.assertSuccess(process.Continue())
        self.pull_stops([process, gpu_process])
        self.assert_target_sync(gpu_process, target)
        self.assertEqual(gpu_process.GetStopID(), gpu_stop_id + 1)

    def test_host_breakpoint_stops_the_gpu(self):
        """A host breakpoint stops the running GPU for eStopReasonTargetSync
        with the host target. Of several GPU threads, the one that carries the
        group's interrupt reports the target sync, and the others no reason."""
        self.set_plugin_env("LLDB_MOCK_GPU_MULTI_THREAD")
        target, process, thread, _ = self.run_to_host_breakpoint(MODE_BREAKPOINT)
        gpu_process = self.gpu_process

        self.continue_to_group_stop(process, gpu_process)
        self.assertStopReason(thread.GetStopReason(), lldb.eStopReasonBreakpoint)
        self.assert_target_sync(gpu_process, target)
        self.assertEqual(gpu_process.GetNumThreads(), 3)
        reasons = [t.GetStopReason() for t in gpu_process.threads]
        self.assertEqual(reasons.count(lldb.eStopReasonTargetSync), 1)

    def test_interrupting_the_host_stops_the_gpu(self):
        """Interrupting the host in asynchronous mode stops the GPU too. The
        host's stop, which Process::Halt's listener delivers, leaves it stopped
        for the user: a resume of the GPU resumes it too."""
        target, process, thread, _ = self.run_to_host_breakpoint(MODE_SPIN)
        gpu_process = self.gpu_process

        self.continue_async(process, gpu_process)
        self.assertSuccess(process.Stop())
        self.pull_events_until(lambda: gpu_process.GetState() == lldb.eStateStopped)
        self.assertState(process.GetState(), lldb.eStateStopped)
        self.assert_target_sync(gpu_process, target)

        self.set_global(target, "g_spin", 0)
        gpu_stop_id = gpu_process.GetStopID()
        self.assertSuccess(gpu_process.Continue())
        self.pull_events_until(
            lambda: process.GetState() == lldb.eStateStopped
            and thread.GetStopReason() == lldb.eStopReasonBreakpoint
        )
        self.pull_events_until(lambda: gpu_process.GetState() == lldb.eStateStopped)
        self.assertEqual(gpu_process.GetStopID(), gpu_stop_id + 1)
        self.assert_target_sync(gpu_process, target)

    def test_false_condition_does_not_stop_the_gpu(self):
        """A breakpoint whose condition is false stops the host only until
        the client evaluates the condition and resumes it, which leaves the
        GPU running."""
        target, process, thread, _ = self.run_to_host_breakpoint(MODE_FALSE_CONDITION)
        gpu_process = self.gpu_process
        false_bp = target.BreakpointCreateByName("host_conditional_breakpoint")
        # A false condition does not count as a hit, so leave a mark in g_sum
        # to show that the client evaluated it.
        false_bp.SetCondition("(g_sum = 7) == 0")
        gpu_stop_id = gpu_process.GetStopID()

        self.continue_to_group_stop(process, gpu_process)
        self.assertEqual(target.FindFirstGlobalVariable("g_sum").GetValueAsSigned(), 7)
        self.assertStopReason(thread.GetStopReason(), lldb.eStopReasonBreakpoint)
        self.assertEqual(
            thread.GetFrameAtIndex(1).GetLineEntry().GetLine(),
            line_number("main.c", "// second host breakpoint"),
        )
        self.assert_target_sync(gpu_process, target)
        # One GPU stop, for the host's second breakpoint only.
        self.assertEqual(gpu_process.GetStopID() - gpu_stop_id, 1)
