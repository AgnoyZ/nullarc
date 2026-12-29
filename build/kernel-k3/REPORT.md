# K3 Fault Isolation Report

Branch: AgnoyZ/kernel-k3-fault-isolation
Baseline: 9de14717cfbc1c725fd22b46ad1152f7ae853d42

## Steps 1–6

1. Created the branch from the requested baseline. Verified phx_os_mutex_sleep uses a relative nanosecond timeout and atomically releases/reacquires the mutex. Simulator uses a broadcast condition variable, and XNU uses IOLockSleepDeadline plus IOLockWakeup(..., false). No OS interface changes were required.
2. Added scheduler wakeups on retire, reset generation publication, and device-lost latch. Scheduler::wait and the native client wait path now use the scheduler condition channel with bounded remaining time and recheck loops.
3. Added a fixed 32-entry PID quarantine with compositor immunity, registration/open checks, submit checks, and deterministic replacement.
4. Added a fixed 16-entry structured fault history ring with total and dropped counters, and hardened watchdog attribution to skip compositor contexts.
5. TMPDIR=/tmp/nullarc-kernel-k3-r3 make -j1 test-core passed 48/48 under ASan + UBSan, including test_k3_fault_isolation.
6. TMPDIR=/tmp/nullarc-kernel-k3-r3 make -j1 test-core-tsan passed 9/9 with zero TSan races, including tsan_k3_fault_isolation. git diff --check passed. The V2 tables diff is empty and kKextBuild = 36. Modified-file scans found no forbidden dependency names or SYSCTL_PROC/EAGAIN additions.

## Step 7

Follow-up commit updates PR #312 at https://github.com/AgnoyZ/nullarc/pull/312. Offline simulator verification only. Live kext, AuxKC, GPU, and WindowServer acceptance require separate owner authorization.

Final commit SHA: 562e8a846960ef5eb7b2005953cd0aa4bdf2760b.
