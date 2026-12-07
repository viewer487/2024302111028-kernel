#include "param.h"
#include "types.h"
#include "memlayout.h"
#include "elf.h"
#include "riscv.h"
#include "defs.h"
#include "spinlock.h"
#include "proc.h"
#include "fs.h"
#include "course_sid.h"

// Number of physical pages currently mapped into user address spaces.
// Updated from multiple harts concurrently, so always use atomics.
static uint64 user_pages_used;

static uint64
user_page_cap(void)
{
  return ((PHYSTOP - KERNBASE) / PGSIZE) - LAB3_MEMCAP_DELTA;
}

// Reserve one user page against the memory cap.
// Returns 0 on success, -1 if the cap would be exceeded.
static int
user_page_reserve(void)
{
  uint64 n = __atomic_add_fetch(&user_pages_used, 1, __ATOMIC_SEQ_CST);
  if (n > user_page_cap()) {
    __atomic_sub_fetch(&user_pages_used, 1, __ATOMIC_SEQ_CST);
    return -1;
  }
  return 0;
}

// Give back one user page reservation.
static void
user_page_release(void)
{
  uint64 old = __atomic_load_n(&user_pages_used, __ATOMIC_SEQ_CST);
  while (old > 0 &&
         !__atomic_compare_exchange_n(&user_pages_used, &old, old - 1, 0,
                                      __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
    ;
}

// ---------------------------------------------------------------------
// lab5: copy-on-write fork, LAB5_REFCNT_SCHEME 2 (page-table scan).
//
// * kalloc.c keeps a global refcnt[] so kfree(pa) is always safe:
//   kalloc = 1, uvmcopy sharing = +1, cow copy / unmap = -1 (kderef).
// * On a COW write fault with refcnt > 1, the scheme-2 reverse lookup
//   (scan every live process page table for another mapping of pa)
//   decides whether the page is really still shared.  References held
//   only by page tables that are already being torn down (exec's old
//   table, a freeproc in progress) are not visible to the scan, so the
//   faulting process can take the page over without a useless copy.
//
// cowlock serializes the scan with everything that adds sharing
// (uvmcopy), with COW resolution, and with page-table-page frees
// (freewalk), so a scanner never walks a page-table page being freed
// and two harts faulting on the same page copy it exactly once.
// ---------------------------------------------------------------------
#if LAB5_REFCNT_SCHEME != 2
#error "vm.c only implements LAB5_REFCNT_SCHEME 2 (page-table scan)"
#endif

extern struct proc proc[NPROC];
static struct spinlock cowlock;
static uint64 cow_copy_total; // pmc(0): COW faults that copied a page

// Does pagetable map physical page pa at a user leaf PTE?
static int
pt_maps_pa(pagetable_t pt, uint64 pa)
{
  for (int i = 0; i < 512; i++) {
    pte_t e2 = pt[i];
    if ((e2 & PTE_V) == 0 || (e2 & (PTE_R | PTE_W | PTE_X)) != 0)
      continue;
    pagetable_t l1 = (pagetable_t)PTE2PA(e2);
    for (int j = 0; j < 512; j++) {
      pte_t e1 = l1[j];
      if ((e1 & PTE_V) == 0 || (e1 & (PTE_R | PTE_W | PTE_X)) != 0)
        continue;
      pagetable_t l0 = (pagetable_t)PTE2PA(e1);
      for (int k = 0; k < 512; k++) {
        pte_t e0 = l0[k];
        if ((e0 & PTE_V) && (e0 & PTE_U) == 0 && (e0 & PTE_COW) == 0)
          continue; // trampoline / trapframe: never shared user memory
        if ((e0 & PTE_V) && PTE2PA(e0) == pa)
          return 1;
      }
    }
  }
  return 0;
}

// Is pa mapped by some process page table other than self?
// Caller must hold cowlock.
static int
cow_shared(uint64 pa, pagetable_t self)
{
  struct proc *p;

  if (!holding(&cowlock))
    panic("cow_shared");
  for (p = proc; p < &proc[NPROC]; p++) {
    pagetable_t pt = __atomic_load_n(&p->pagetable, __ATOMIC_ACQUIRE);
    if (pt == 0 || pt == self)
      continue;
    if (pt_maps_pa(pt, pa))
      return 1;
  }
  return 0;
}

/*
 * the kernel's page table.
 */
pagetable_t kernel_pagetable;

extern char etext[]; // kernel.ld sets this to end of kernel code.

extern char trampoline[]; // trampoline.S

// Make a direct-map page table for the kernel.
pagetable_t
kvmmake(void)
{
  pagetable_t kpgtbl;

  kpgtbl = (pagetable_t)kalloc();
  memset(kpgtbl, 0, PGSIZE);

  // uart registers
  kvmmap(kpgtbl, UART0, UART0, PGSIZE, PTE_R | PTE_W);

  // virtio mmio disk interface
  kvmmap(kpgtbl, VIRTIO0, VIRTIO0, PGSIZE, PTE_R | PTE_W);

  // PLIC
  kvmmap(kpgtbl, PLIC, PLIC, 0x4000000, PTE_R | PTE_W);

  // map kernel text executable and read-only.
  kvmmap(kpgtbl, KERNBASE, KERNBASE, (uint64)etext - KERNBASE, PTE_R | PTE_X);

  // map kernel data and the physical RAM we'll make use of.
  kvmmap(kpgtbl, (uint64)etext, (uint64)etext, PHYSTOP - (uint64)etext,
         PTE_R | PTE_W);

  // map the trampoline for trap entry/exit to
  // the highest virtual address in the kernel.
  kvmmap(kpgtbl, TRAMPOLINE, (uint64)trampoline, PGSIZE, PTE_R | PTE_X);

  // allocate and map a kernel stack for each process.
  proc_mapstacks(kpgtbl);

  return kpgtbl;
}

// add a mapping to the kernel page table.
// only used when booting.
// does not flush TLB or enable paging.
void
kvmmap(pagetable_t kpgtbl, uint64 va, uint64 pa, uint64 sz, int perm)
{
  if (mappages(kpgtbl, va, sz, pa, perm) != 0)
    panic("kvmmap");
}

// Initialize the kernel_pagetable, shared by all CPUs.
void
kvminit(void)
{
  initlock(&cowlock, "cow");
  kernel_pagetable = kvmmake();
}

// Switch the current CPU's h/w page table register to
// the kernel's page table, and enable paging.
void
kvminithart()
{
  // wait for any previous writes to the page table memory to finish.
  sfence_vma();

  w_satp(MAKE_SATP(kernel_pagetable));

  // flush stale entries from the TLB.
  sfence_vma();
}

// Return the address of the PTE in page table pagetable
// that corresponds to virtual address va.  If alloc!=0,
// create any required page-table pages.
//
// The risc-v Sv39 scheme has three levels of page-table
// pages. A page-table page contains 512 64-bit PTEs.
// A 64-bit virtual address is split into five fields:
//   39..63 -- must be zero.
//   30..38 -- 9 bits of level-2 index.
//   21..29 -- 9 bits of level-1 index.
//   12..20 -- 9 bits of level-0 index.
//    0..11 -- 12 bits of byte offset within the page.
pte_t *
walk(pagetable_t pagetable, uint64 va, int alloc)
{
  if (va >= MAXVA)
    panic("walk");

  for (int level = 2; level > 0; level--) {
    pte_t *pte = &pagetable[PX(level, va)];
    if (*pte & PTE_V) {
      pagetable = (pagetable_t)PTE2PA(*pte);
    } else {
      if (!alloc || (pagetable = (pde_t *)kalloc()) == 0)
        return 0;
      memset(pagetable, 0, PGSIZE);
      // make the zeroed page visible before publishing it: other harts
      // may be scanning this page table concurrently (lab5 cow_shared).
      __sync_synchronize();
      *pte = PA2PTE(pagetable) | PTE_V;
    }
  }
  return &pagetable[PX(0, va)];
}

// Look up a virtual address, return the physical address,
// or 0 if not mapped.
// Can only be used to look up user pages.
uint64
walkaddr(pagetable_t pagetable, uint64 va)
{
  pte_t *pte;
  uint64 pa;

  if (va >= MAXVA)
    return 0;

  pte = walk(pagetable, va, 0);
  if (pte == 0)
    return 0;
  if ((*pte & PTE_V) == 0)
    return 0;
  if ((*pte & PTE_U) == 0)
    return 0;
  pa = PTE2PA(*pte);
  return pa;
}

// Create PTEs for virtual addresses starting at va that refer to
// physical addresses starting at pa.
// va and size MUST be page-aligned.
// Returns 0 on success, -1 if walk() couldn't
// allocate a needed page-table page.
int
mappages(pagetable_t pagetable, uint64 va, uint64 size, uint64 pa, int perm)
{
  uint64 a, last;
  pte_t *pte;

  if ((va % PGSIZE) != 0)
    panic("mappages: va not aligned");

  if ((size % PGSIZE) != 0)
    panic("mappages: size not aligned");

  if (size == 0)
    panic("mappages: size");

  a = va;
  last = va + size - PGSIZE;
  for (;;) {
    if ((pte = walk(pagetable, a, 1)) == 0)
      return -1;
    if (*pte & PTE_V)
      panic("mappages: remap");
    *pte = PA2PTE(pa) | perm | PTE_V;
    if (a == last)
      break;
    a += PGSIZE;
    pa += PGSIZE;
  }
  return 0;
}

// create an empty user page table.
// returns 0 if out of memory.
pagetable_t
uvmcreate()
{
  pagetable_t pagetable;
  pagetable = (pagetable_t)kalloc();
  if (pagetable == 0)
    return 0;
  memset(pagetable, 0, PGSIZE);
  return pagetable;
}

// Remove npages of mappings starting from va. va must be
// page-aligned. It's OK if the mappings don't exist.
// Optionally free the physical memory.
void
uvmunmap(pagetable_t pagetable, uint64 va, uint64 npages, int do_free)
{
  uint64 a;
  pte_t *pte;

  if ((va % PGSIZE) != 0)
    panic("uvmunmap: not aligned");

  for (a = va; a < va + npages * PGSIZE; a += PGSIZE) {
    if ((pte = walk(pagetable, a, 0)) == 0) // leaf page table entry allocated?
      continue;
    if ((*pte & PTE_V) == 0) // has physical page been allocated?
      continue;
    uint64 pa = PTE2PA(*pte);
    *pte = 0;
    // drop this mapping's reference; the page (and its lab3 memcap
    // slot) is released only when the last sharer goes away.
    if (do_free && kderef((void *)pa))
      user_page_release();
  }
}

// Allocate PTEs and physical memory to grow a process from oldsz to
// newsz, which need not be page aligned.  Returns new size or 0 on error.
uint64
uvmalloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz, int xperm)
{
  char *mem;
  uint64 a;

  if (newsz < oldsz)
    return oldsz;

  oldsz = PGROUNDUP(oldsz);
  for (a = oldsz; a < newsz; a += PGSIZE) {
    if (user_page_reserve() < 0) {
      uvmdealloc(pagetable, a, oldsz);
      return 0;
    }

    mem = kalloc();
    if (mem == 0) {
      user_page_release();
      uvmdealloc(pagetable, a, oldsz);
      return 0;
    }
    memset(mem, 0, PGSIZE);
    if (mappages(pagetable, a, PGSIZE, (uint64)mem, PTE_R | PTE_U | xperm) !=
        0) {
      kfree(mem);
      user_page_release();
      uvmdealloc(pagetable, a, oldsz);
      return 0;
    }
  }

  return newsz;
}

// Deallocate user pages to bring the process size from oldsz to
// newsz.  oldsz and newsz need not be page-aligned, nor does newsz
// need to be less than oldsz.  oldsz can be larger than the actual
// process size.  Returns the new process size.
uint64
uvmdealloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz)
{
  if (newsz >= oldsz)
    return oldsz;

  if (PGROUNDUP(newsz) < PGROUNDUP(oldsz)) {
    int npages = (PGROUNDUP(oldsz) - PGROUNDUP(newsz)) / PGSIZE;
    uvmunmap(pagetable, PGROUNDUP(newsz), npages, 1);
  }

  return newsz;
}

// Recursively free page-table pages.
// All leaf mappings must already have been removed.
void
freewalk(pagetable_t pagetable)
{
  // there are 2^9 = 512 PTEs in a page table.
  for (int i = 0; i < 512; i++) {
    pte_t pte = pagetable[i];
    if ((pte & PTE_V) && (pte & (PTE_R | PTE_W | PTE_X)) == 0) {
      // this PTE points to a lower-level page table.
      uint64 child = PTE2PA(pte);
      freewalk((pagetable_t)child);
      pagetable[i] = 0;
    } else if (pte & PTE_V) {
      panic("freewalk: leaf");
    }
  }
  kfree((void *)pagetable);
}

// Free user memory pages,
// then free page-table pages.
void
uvmfree(pagetable_t pagetable, uint64 sz)
{
  if (sz > 0)
    uvmunmap(pagetable, 0, PGROUNDUP(sz) / PGSIZE, 1);
  // a concurrent cow_shared() scan must not walk freed page-table pages.
  acquire(&cowlock);
  freewalk(pagetable);
  release(&cowlock);
}

// Given a parent process's page table, copy
// its memory into a child's page table.
// Copies both the page table and the
// physical memory.
// returns 0 on success, -1 on failure.
// frees any allocated pages on failure.
int
uvmcopy(pagetable_t old, pagetable_t new, uint64 sz)
{
  pte_t *pte;
  uint64 pa, i;
  uint flags;

  // lab5: no physical copying at fork.  Every present page is shared
  // (refcnt + 1).  Writable pages lose PTE_W in BOTH parent and child and
  // gain PTE_COW; read-only pages (text) stay read-only and are simply
  // shared, so writes to them still fault and kill the process.
  acquire(&cowlock);
  for (i = 0; i < sz; i += PGSIZE) {
    if ((pte = walk(old, i, 0)) == 0)
      continue; // page table entry hasn't been allocated
    if ((*pte & PTE_V) == 0)
      continue; // not present (lazy sbrk page): nothing to share
    pa = PTE2PA(*pte);
    flags = PTE_FLAGS(*pte);
    if (flags & (PTE_W | PTE_COW))
      flags = (flags & ~PTE_W) | PTE_COW;
    if (mappages(new, i, PGSIZE, pa, flags) != 0)
      goto err;
    kref_inc((void *)pa);
    *pte = PA2PTE(pa) | flags; // parent loses write access, too
  }
  release(&cowlock);
  // the parent's PTEs lost PTE_W; flush this hart's stale TLB entries.
  sfence_vma();
  return 0;

err:
  release(&cowlock);
  sfence_vma();
  uvmunmap(new, 0, i / PGSIZE, 1);
  return -1;
}

// mark a PTE invalid for user access.
// used by exec for the user stack guard page.
void
uvmclear(pagetable_t pagetable, uint64 va)
{
  pte_t *pte;

  pte = walk(pagetable, va, 0);
  if (pte == 0)
    panic("uvmclear");
  *pte &= ~PTE_U;
}

// Copy from kernel to user.
// Copy len bytes from src to virtual address dstva in a given page table.
// Return 0 on success, -1 on error.
int
copyout(pagetable_t pagetable, uint64 psz, uint64 dstva, char *src, uint64 len)
{
  uint64 n, va0, pa0;
  pte_t *pte;

  while (len > 0) {
    va0 = PGROUNDDOWN(dstva);
    if (va0 >= MAXVA)
      return -1;

    pa0 = walkaddr(pagetable, va0);
    if (pa0 == 0) {
      if ((pa0 = vmfault(pagetable, psz, va0, 0)) == 0) {
        return -1;
      }
    }

    pte = walk(pagetable, va0, 0);
    if ((*pte & PTE_W) == 0) {
      // a COW page gets its private copy first (lab5);
      // forbid copyout over read-only user text pages.
      if ((*pte & PTE_COW) == 0 || uvmcow(pagetable, va0) != 0)
        return -1;
      pa0 = PTE2PA(*pte);
    }

    n = PGSIZE - (dstva - va0);
    if (n > len)
      n = len;
    memmove((void *)(pa0 + (dstva - va0)), src, n);

    len -= n;
    src += n;
    dstva = va0 + PGSIZE;
  }
  return 0;
}

// Copy from user to kernel.
// Copy len bytes to dst from virtual address srcva in a given page table.
// Return 0 on success, -1 on error.
int
copyin(pagetable_t pagetable, uint64 psz, char *dst, uint64 srcva, uint64 len)
{
  uint64 n, va0, pa0;

  while (len > 0) {
    va0 = PGROUNDDOWN(srcva);
    pa0 = walkaddr(pagetable, va0);
    if (pa0 == 0) {
      if ((pa0 = vmfault(pagetable, psz, va0, 1)) == 0) {
        return -1;
      }
    }
    n = PGSIZE - (srcva - va0);
    if (n > len)
      n = len;
    memmove(dst, (void *)(pa0 + (srcva - va0)), n);

    len -= n;
    dst += n;
    srcva = va0 + PGSIZE;
  }
  return 0;
}

// Copy a null-terminated string from user to kernel.
// Copy bytes to dst from virtual address srcva in a given page table,
// until a '\0', or max.
// Return 0 on success, -1 on error.
int
copyinstr(pagetable_t pagetable, uint64 psz, char *dst, uint64 srcva,
          uint64 max)
{
  uint64 n, va0, pa0;
  int got_null = 0;

  while (got_null == 0 && max > 0) {
    va0 = PGROUNDDOWN(srcva);
    pa0 = walkaddr(pagetable, va0);
    if (pa0 == 0) {
      if ((pa0 = vmfault(pagetable, psz, va0, 1)) == 0) {
        return -1;
      }
    }
    n = PGSIZE - (srcva - va0);
    if (n > max)
      n = max;

    char *p = (char *)(pa0 + (srcva - va0));
    while (n > 0) {
      if (*p == '\0') {
        *dst = '\0';
        got_null = 1;
        break;
      } else {
        *dst = *p;
      }
      --n;
      --max;
      p++;
      dst++;
    }

    srcva = va0 + PGSIZE;
  }
  if (got_null) {
    return 0;
  } else {
    return -1;
  }
}

// allocate and map user memory if process is referencing a page
// that was lazily allocated in sys_sbrk().
// returns 0 if va is invalid or already mapped, or if
// out of physical memory, and physical address if successful.
uint64
vmfault(pagetable_t pagetable, uint64 psz, uint64 va, int read)
{
  uint64 mem;

  if (va >= psz)
    return 0;
  va = PGROUNDDOWN(va);
  if (ismapped(pagetable, va)) {
    return 0;
  }
  if (user_page_reserve() < 0)
    return 0;
  mem = (uint64)kalloc();
  if (mem == 0) {
    user_page_release();
    return 0;
  }
  memset((void *)mem, 0, PGSIZE);
  if (mappages(pagetable, va, PGSIZE, mem, PTE_W | PTE_U | PTE_R) != 0) {
    kfree((void *)mem);
    user_page_release();
    return 0;
  }
  return mem;
}

// lab5 cow_alloc: resolve a write to a copy-on-write page at va.
// Returns 0 if the page is now writable, -1 if the write must fail
// (process killed, out of memory / memcap), and 1 if va is not a COW
// page at all (illegal write to read-only page, or not mapped: caller
// decides what to do).
int
uvmcow(pagetable_t pagetable, uint64 va)
{
  struct proc *p = myproc();
  pte_t *pte;
  uint64 pa;
  uint flags;
  char *mem;

  if (va >= MAXVA)
    return 1;
  va = PGROUNDDOWN(va);
  pte = walk(pagetable, va, 0);
  if (pte == 0 || (*pte & PTE_V) == 0 || (*pte & PTE_U) == 0 ||
      (*pte & PTE_COW) == 0)
    return 1;

#if LAB5_KILL_SEMANTICS == 0
  // semantics 0: a killed process terminates at once, no copy is made.
  if (p && killed(p))
    return -1;
#endif

  acquire(&cowlock);
  // re-read under the lock: another hart may have changed sharing.
  pa = PTE2PA(*pte);
  flags = PTE_FLAGS(*pte);
  if ((flags & PTE_COW) == 0) {
    release(&cowlock);
    return 0;
  }

  // sole owner (refcnt == 1), or the other references belong only to page
  // tables that are being torn down (scheme-2 scan finds no live
  // mapping): restore PTE_W in place, no copy, not counted by pmc(0).
  if (kref_get((void *)pa) == 1 || !cow_shared(pa, pagetable)) {
    *pte = PA2PTE(pa) | ((flags | PTE_W) & ~PTE_COW);
    release(&cowlock);
    return 0;
  }

  // really shared: give this process its own copy.
  if (user_page_reserve() < 0) {
    release(&cowlock);
    return -1;
  }
  if ((mem = kalloc()) == 0) {
    user_page_release();
    release(&cowlock);
    return -1;
  }
  memmove(mem, (char *)pa, PGSIZE);
  *pte = PA2PTE(mem) | ((flags | PTE_W) & ~PTE_COW);
  if (kderef((void *)pa)) // cannot normally be last, but keep memcap exact
    user_page_release();
  __atomic_add_fetch(&cow_copy_total, 1, __ATOMIC_SEQ_CST);

  int warn = 0;
  if (p) {
    p->cow_copies++;
    // LAB5_COW_BUDGET: degrade gracefully -- warn once, keep copying.
    if (p->cow_copies == LAB5_COW_BUDGET)
      warn = 1;
  }
  release(&cowlock);
  if (warn)
    printk("cow: pid %d reached COW copy budget (%d), continuing\n", p->pid,
           LAB5_COW_BUDGET);
  return 0;
}

// lab5 pmc(which): 0 = total COW copies since boot,
// 1 = physical pages currently shared (refcnt > 1).
uint64
cow_pmc(int which)
{
  if (which == 0)
    return __atomic_load_n(&cow_copy_total, __ATOMIC_SEQ_CST);
  if (which == 1)
    return kshared_pages();
  return (uint64)-1;
}

static void
dump_level(pagetable_t pt, int level, uint64 vabase)
{
  for (int i = 0; i < 512; i++) {
    pte_t pte = pt[i];
    if ((pte & PTE_V) == 0)
      continue;
    uint64 va = vabase | ((uint64)i << PXSHIFT(level));
    for (int d = level; d < 2; d++)
      printk(" ..");
    printk(" ..%d: va 0x%lx pte 0x%lx pa 0x%lx %s%s%s%s%s\n", i, va, pte,
           PTE2PA(pte), (pte & PTE_R) ? "R" : "-", (pte & PTE_W) ? "W" : "-",
           (pte & PTE_X) ? "X" : "-", (pte & PTE_U) ? "U" : "-",
           (pte & PTE_COW) ? " COW" : "");
    if (level > 0 && (pte & (PTE_R | PTE_W | PTE_X)) == 0)
      dump_level((pagetable_t)PTE2PA(pte), level - 1, va);
  }
}

// lab3: print every valid PTE of a page table (debug / regression aid).
void
dump_pagetable(pagetable_t pagetable)
{
  printk("page table 0x%lx\n", (uint64)pagetable);
  dump_level(pagetable, 2, 0);
}

int
ismapped(pagetable_t pagetable, uint64 va)
{
  pte_t *pte = walk(pagetable, va, 0);
  if (pte == 0) {
    return 0;
  }
  if (*pte & PTE_V) {
    return 1;
  }
  return 0;
}
