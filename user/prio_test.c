// prio_test.c — lab4 LAB4_POLICY_ID = 8 observation program (self-written,
// as required for IDs 8-9 by README-tests.md).
//
// Policy 8: 4 static priority levels (0..3), the larger value runs first,
// equal levels round-robin with a LAB2_TICK slice.  setickets(n) selects
// the level: n=1 -> 0, n=2 -> 1, n=3 -> 2, n>=4 -> 3.
//
// Setup: NHIGH (> number of harts) CPU-bound children at level 2 run for
// HIGH_TICKS; one CPU-bound child at level 1 runs for the whole test.
// The parent sits at level 3 so it can always wake up to sample.
// Assertions:
//   1. while the level-2 group is alive, the level-1 child gets
//      (almost) no CPU: boundary of "high runs exclusively";
//   2. after the level-2 group has exited, the level-1 child runs.
//
// Output: RESULT prio_low_during_high = <n>, RESULT prio_low_after = <n>,
//         RESULT prio_high_total = <n>, then PASS: prio / FAIL: ...

#include "common.h"

#define NHIGH 4          // > CPUS (Makefile default 3) so the high group saturates all harts
#define HIGH_TICKS 40
#define LOW_TICKS 100

int main(void) {
  int hi[NHIGH];

  setickets(4);                         // parent: level 3
  unsigned long dl_high = deadline_after(HIGH_TICKS);
  unsigned long dl_low = deadline_after(LOW_TICKS);

  int lo = fork();
  if (lo == 0) { setickets(2); burn_until(dl_low); exit(0); }   // level 1
  ASSERT(lo > 0, "fork 失败");
  for (int i = 0; i < NHIGH; i++) {
    hi[i] = fork();
    if (hi[i] == 0) { setickets(3); burn_until(dl_high); exit(0); } // level 2
    ASSERT(hi[i] > 0, "fork 失败");
  }

  // window 1: high group alive (leave a few ticks of slack at both ends)
  sleep(3);
  int l0 = cpu_of(lo);
  int h0 = 0;
  for (int i = 0; i < NHIGH; i++)
    h0 += cpu_of(hi[i]);
  sleep(HIGH_TICKS - 10);
  int l1 = cpu_of(lo);
  int h1 = 0;
  for (int i = 0; i < NHIGH; i++)
    h1 += cpu_of(hi[i]);

  // reap the high group; after that the low child must get the CPU
  for (int i = 0; i < NHIGH; i++)
    wait(0);
  int l2 = cpu_of(lo);
  sleep(20);
  int l3 = cpu_of(lo);
  kill(lo);
  wait(0);

  ASSERT(l0 >= 0 && l1 >= 0 && l2 >= 0 && l3 >= 0, "schedstat 采样失败");
  int during = l1 - l0;
  int after = l3 - l2;
  int high = h1 - h0;
  printf("RESULT prio_low_during_high = %d\n", during);
  printf("RESULT prio_low_after = %d\n", after);
  printf("RESULT prio_high_total = %d\n", high);
  ASSERT(high > HIGH_TICKS - 10, "高优先级组 CPU 采样过少");
  ASSERT(during <= 2, "高优先级进程运行期间低优先级进程仍获得 CPU");
  ASSERT(after > 10, "高优先级进程退出后低优先级进程未获得 CPU");
  PASS("prio");
  return 0;
}
