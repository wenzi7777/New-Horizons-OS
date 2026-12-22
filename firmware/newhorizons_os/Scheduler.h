#pragma once

#include <Arduino.h>

namespace nhos {

// Cooperative, non-preemptive task table for the runtime loop.
//
// Deliberately NOT built on FreeRTOS tasks. Every module in this firmware
// shares state through plain members with no locking anywhere, which is only
// safe because exactly one thread ever touches them. The value this class
// adds is accounting and introspection, not concurrency: it replaces a
// hardcoded call list with a table that can be measured, named, and reported.
//
// Dispatch is in registration order, so a table registered in the order the
// old loop() called things behaves identically to it -- with one exception,
// the urgent task (setUrgentTask): whenever any other task returns and the
// urgent one says it is due, it runs right then rather than at its place in
// the order. For the scan that bounds start lateness by the longest SINGLE
// task instead of the sum of everything between the late task and the scan:
// a 15 ms `status` followed by the 2.5 ms IMU read made scans 6.5 ms late,
// where the status alone would have been ~2 ms.
class Scheduler {
 public:
  // Returns false when the runtime is parked (soft-off) and only alwaysRun
  // tasks should be dispatched. Evaluated lazily, per task, so a task that
  // flips the gate mid-tick affects the tasks after it exactly as the
  // equivalent `if` in the old loop() did.
  using RuntimeGate = bool (*)();
  using TaskFn = void (*)();
  // Cheap check, called after every other task: is the urgent task due now.
  using DueFn = bool (*)();

  struct TaskStats {
    uint32_t invocations = 0;
    uint32_t lastUs = 0;
    uint32_t maxUs = 0;
    uint64_t totalUs = 0;
    uint32_t windowUs = 0;  // accumulated within the current CPU window
    uint16_t cpuPermille = 0;
  };

  void setRuntimeGate(RuntimeGate gate) { gate_ = gate; }

  bool registerTask(const char* name, TaskFn fn, bool alwaysRun, uint32_t periodUs = 0);
  // Internal switch, for the firmware's own modules. Independent of the
  // operator stop below: a task runs only when both say it may.
  bool setEnabled(const char* name, bool enabled);

  // --- Operator control (task_stop / task_start / task_set_period) --------
  //
  // Runtime only, never persisted: a reboot brings every task back with its
  // registered period, so a mistaken stop can never brick a device.
  //
  // Protection is enforced HERE, not in whatever UI sends the command. A
  // protected task is one whose absence leaves the device unreachable
  // (control, the transport) or its power unsupervised; every alwaysRun task
  // is protected implicitly.
  enum class OpResult : uint8_t {
    Ok = 0,
    UnknownTask,
    Protected,
    AlreadyStopped,
    AlreadyRunning,
    FixedPeriod,
    PeriodOutOfRange,
  };
  static constexpr uint32_t kMaxOperatorPeriodUs = 10000000;  // 10 s

  bool setProtected(const char* name);
  // The task's rate is owned elsewhere (scan_stream: set_scan_timing), so an
  // operator period would be overridden or, worse, fight it.
  bool setFixedPeriod(const char* name);
  OpResult operatorStop(const char* name);
  OpResult operatorStart(const char* name);
  // periodUs 0 means "every pass"; resetPeriod restores the registered one.
  OpResult operatorSetPeriod(const char* name, uint32_t periodUs);
  OpResult operatorResetPeriod(const char* name);
  bool exists(const char* name) const { return indexOf(name) >= 0; }
  bool isProtected(const char* name) const;
  static const char* opResultCode(OpResult result);
  // The task (already registered) that may jump the order. It still obeys
  // enabled/gate/period like any task, and still runs at its own place too
  // (where it finds nothing due and returns at once).
  bool setUrgentTask(const char* name, DueFn due);

  // Runs one pass over the table. Call once per loop() iteration.
  void tick();

  uint32_t tickCount() const { return ticks_; }
  uint32_t maxTickUs() const { return maxTickUs_; }
  // Share of wall time spent inside the dispatch loop, over the last window.
  //
  // Deliberately NOT a deadline alarm. An earlier version compared each
  // tick against the scan interval and called the excess an "overrun", which
  // fired on 4083 of 4085 ticks on real hardware -- a tick that performs a
  // scan legitimately consumes most of a frame period, so the counter only
  // ever restated "the device is busy". ScanHealth::overrunFrames is the
  // authority on missed sampling deadlines; this reports load, and the
  // per-task figures below attribute it.
  uint16_t busyPermille() const { return busyPermille_; }
  uint8_t taskCount() const { return count_; }
  uint32_t urgentRuns() const { return urgentRuns_; }

  // withTasks false: the totals only (`status`; the list alone is over 5 KB).
  String statusJson(bool withTasks = true) const;
  // Column-aligned `ps`-style dump for /proc/tasks.
  String tasksText() const;

 private:
  static constexpr uint8_t kMaxTasks = 24;
  // Rolling window over which per-task CPU share is computed.
  static constexpr uint32_t kCpuWindowUs = 1000000;

  struct Task {
    const char* name = nullptr;
    TaskFn fn = nullptr;
    uint32_t periodUs = 0;
    uint32_t defaultPeriodUs = 0;
    uint32_t nextDueUs = 0;
    bool alwaysRun = false;
    bool enabled = true;
    bool isProtected = false;
    bool fixedPeriod = false;
    bool operatorStopped = false;
    TaskStats stats;
  };

  int8_t indexOf(const char* name) const;
  // Runs task `index` if it is enabled, allowed by the gate and due.
  bool dispatch(uint8_t index);
  void closeCpuWindowIfDue(uint32_t nowUs);

  Task tasks_[kMaxTasks];
  uint8_t count_ = 0;
  RuntimeGate gate_ = nullptr;
  int8_t urgent_ = -1;
  DueFn urgentDue_ = nullptr;
  uint32_t urgentRuns_ = 0;  // times the urgent task jumped the order
  uint32_t ticks_ = 0;
  uint32_t maxTickUs_ = 0;
  uint16_t busyPermille_ = 0;
  uint32_t windowBusyUs_ = 0;
  uint32_t windowStartedUs_ = 0;
};

}  // namespace nhos
