#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "proc.h"
#include "vm.h"

uint64
sys_exit(void)
{
  int n;
  argint(0, &n);
  kexit(n);
  return 0; // not reached
}

uint64
sys_getpid(void)
{
  return myproc()->pid;
}

uint64
sys_fork(void)
{
  return kfork();
}

uint64
sys_wait(void)
{
  uint64 p;
  argaddr(0, &p);
  return kwait(p);
}

uint64
sys_sbrk(void)
{
  uint64 addr;
  int t;
  int n;

  argint(0, &n);
  argint(1, &t);
  addr = myproc()->sz;

  if (t == SBRK_EAGER || n < 0) {
    if (growproc(n) < 0) {
      return -1;
    }
  } else {
    // Lazily allocate memory for this process: increase its memory
    // size but don't allocate memory. If the processes uses the
    // memory, vmfault() will allocate it.
    if (addr + n < addr)
      return -1;
    if (addr + n > TRAPFRAME)
      return -1;
    myproc()->sz += n;
  }
  return addr;
}

uint64
sys_pause(void)
{
  int n;
  uint ticks0;

  argint(0, &n);
  if (n < 0)
    n = 0;
  acquire(&tickslock);
  ticks0 = ticks;
  while (ticks - ticks0 < n) {
    if (killed(myproc())) {
      release(&tickslock);
      return -1;
    }
    sleep_prepare(&ticks);
    release(&tickslock);
    sleep();
    acquire(&tickslock);
  }
  release(&tickslock);
  return 0;
}

uint64
sys_kill(void)
{
  int pid;

  argint(0, &pid);
  return kkill(pid);
}

// lab4: int schedstat(int pid, int *cpu_ticks, int *last_slice_ticks)
uint64
sys_schedstat(void)
{
  int pid;
  uint64 ucpu, uslice;

  argint(0, &pid);
  argaddr(1, &ucpu);
  argaddr(2, &uslice);
  return kschedstat(pid, ucpu, uslice);
}

// lab4: unsigned long time_rdtime(void) -- raw time CSR, not ticks.
uint64
sys_time_rdtime(void)
{
  return r_time();
}

// lab4: int setickets(int tickets)
// Policy 8 has no lottery: the value is recorded and also selects the
// static priority level (see TICKETS2PRIO in proc.h).
uint64
sys_setickets(void)
{
  int n;
  struct proc *p = myproc();

  argint(0, &n);
  if (n < 1)
    return -1;
  acquire(&p->lock);
  p->tickets = n;
  p->priority = TICKETS2PRIO(n);
  release(&p->lock);
  // a lowered priority takes effect right away.
  if (highest_runnable_prio() > p->priority)
    yield();
  return 0;
}

// lab5: unsigned long long pmc(int which)
uint64
sys_pmc(void)
{
  int which;

  argint(0, &which);
  return cow_pmc(which);
}

// return how many clock tick interrupts have occurred
// since start.
uint64
sys_uptime(void)
{
  uint xticks;

  acquire(&tickslock);
  xticks = ticks;
  release(&tickslock);
  return xticks;
}
