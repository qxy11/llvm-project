#include <unistd.h>

// The mock GPU plug-in connects its GPU when this is called.
void gpu_initialize(void) {}
// The plug-in makes the GPU stop on its own once it runs.
void gpu_stop_when_running(void) {}
// The plug-in makes the GPU stop for the dynamic loader once it runs; the
// client resumes it privately.
void gpu_dyld_stop_when_running(void) {}

enum {
  MODE_BREAKPOINT = 0,      // Go straight to the next host breakpoint.
  MODE_GPU_STOPS = 1,       // The GPU stops while the host spins.
  MODE_SPIN = 2,            // Spin until g_spin is cleared or interrupted.
  MODE_FALSE_CONDITION = 3, // Call host_conditional_breakpoint() once.
  MODE_WAIT = 4,            // Run for a second before the next breakpoint.
  MODE_STEP = 5,            // The GPU stops during a host `next`.
  MODE_GPU_DYLD_STOPS = 6,  // A GPU loader stop while the host runs.
};
// The test can only change globals while the process is stopped, so the
// inferior waits on timers for the client and the plug-in.
enum {
  WAIT_STEP_US = 100 * 1000,
  DYLD_STOP_WAIT_STEPS = 5, // For the client to resume the GPU.
  MODE_WAIT_STEPS = 10,     // For the test to see the host run.
  SPIN_WAIT_STEPS = 300,    // How long the spin modes spin.
};
volatile int g_mode = MODE_BREAKPOINT;
volatile int g_spin = 1;
volatile long g_sum = 0;

void host_breakpoint(void) {}

static void wait_steps(int steps) {
  for (int i = 0; i < steps; ++i)
    usleep(WAIT_STEP_US);
}
// For an expression that has to run for a while.
int host_wait(int steps) {
  wait_steps(steps);
  return steps;
}
void host_conditional_breakpoint(void) {}
// The mock plug-in resumes the GPU here.
void gpu_resume_and_wait_for_resume(void) {}

int main(void) {
  gpu_initialize();
  host_breakpoint();
  if (g_mode == MODE_GPU_STOPS)
    gpu_stop_when_running();
  if (g_mode == MODE_STEP) {
    // clang-format off
    gpu_stop_when_running(); while (g_spin) g_sum++; // step over this line
    // clang-format on
    host_breakpoint(); // after the step
  }
  if (g_mode == MODE_GPU_DYLD_STOPS) {
    gpu_dyld_stop_when_running();
    wait_steps(DYLD_STOP_WAIT_STEPS);
  }
  if (g_mode == MODE_FALSE_CONDITION)
    host_conditional_breakpoint();
  if (g_mode == MODE_WAIT)
    wait_steps(MODE_WAIT_STEPS);
  if (g_mode == MODE_GPU_STOPS || g_mode == MODE_SPIN)
    for (int i = 0; i < SPIN_WAIT_STEPS && g_spin; ++i)
      usleep(WAIT_STEP_US);
  host_breakpoint(); // second host breakpoint
  host_breakpoint();
  return 0;
}
