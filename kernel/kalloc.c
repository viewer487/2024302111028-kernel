// Physical memory allocator, for user processes,
// kernel stacks, page-table pages,
// and pipe buffers. Allocates whole 4096-byte pages.

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "riscv.h"
#include "defs.h"
#include "course_sid.h"

void freerange(void *pa_start, void *pa_end);

extern char end[]; // first address after kernel.
                   // defined by kernel.ld.

struct run
{
  struct run *next;
};

struct
{
  struct spinlock lock;
  struct run *freelist;
  uint64 nfree; // number of pages on freelist
} kmem;

// Pick a free page according to LAB3_ALLOC_ORDER and unlink it from
// the free list.  0 = list head, 1 = list tail, 2 = list midpoint.
// Caller must hold kmem.lock.
static struct run *
take_free_page(void)
{
  struct run *cur;
  struct run *prev;
  uint64 i;

  if (kmem.freelist == 0)
    return 0;

  if (LAB3_ALLOC_ORDER == 0)
    i = 0;
  else if (LAB3_ALLOC_ORDER == 1)
    i = kmem.nfree - 1;
  else
    i = kmem.nfree / 2;

  prev = 0;
  cur = kmem.freelist;
  while (i > 0 && cur->next) {
    prev = cur;
    cur = cur->next;
    i--;
  }

  if (prev)
    prev->next = cur->next;
  else
    kmem.freelist = cur->next;
  kmem.nfree--;
  return cur;
}

void kinit()
{
  initlock(&kmem.lock, "kmem");
  freerange(end, (void *)PHYSTOP);
}

void freerange(void *pa_start, void *pa_end)
{
  char *p;
  p = (char *)PGROUNDUP((uint64)pa_start);
  for (; p + PGSIZE <= (char *)pa_end; p += PGSIZE)
    kfree(p);
}

// ---------------------------------------------------------------------
// lab5: per-physical-page reference counts (global refcnt[] array).
// kalloc sets 1, kref_inc adds a sharer, kderef/kfree drops one and only
// the last drop returns the page to the free pool.  Protected by
// kmem.lock.  LAB5_REFCNT_SCHEME 2 decides "is this COW page still
// shared?" by scanning page tables (see vm.c); this array is what makes
// kfree(pa) safe regardless.
// ---------------------------------------------------------------------
#define NPHYSPAGES ((PHYSTOP - KERNBASE) / PGSIZE)
#define PA2IDX(pa) (((uint64)(pa) - KERNBASE) / PGSIZE)

static ushort refcnt[NPHYSPAGES];
static uint64 nshared; // pages with refcnt > 1 (pmc(1))

static void
checkpa(void *pa, char *who)
{
  if (((uint64)pa % PGSIZE) != 0 || (char *)pa < end || (uint64)pa >= PHYSTOP)
    panic(who);
}

static void
push_free(void *pa)
{
  struct run *r = (struct run *)pa;

  // Fill with junk to catch dangling refs.
  memset(pa, 0x5a, PGSIZE);

  acquire(&kmem.lock);
  r->next = kmem.freelist;
  kmem.freelist = r;
  kmem.nfree++;
  release(&kmem.lock);
}

// Drop one reference to pa; free it when the last one goes.
// Returns 1 if the page was actually freed, 0 if still referenced.
int
kderef(void *pa)
{
  int last;

  checkpa(pa, "kfree");

  acquire(&kmem.lock);
  ushort *c = &refcnt[PA2IDX(pa)];
  if (*c > 1) {
    if (*c == 2)
      nshared--;
    (*c)--;
    last = 0;
  } else {
    // 1 -> 0, or 0 while freerange() seeds the pool at boot.
    *c = 0;
    last = 1;
  }
  release(&kmem.lock);

  if (last)
    push_free(pa);
  return last;
}

// Free the page of physical memory pointed at by pa,
// which normally should have been returned by a
// call to kalloc().  (The exception is when
// initializing the allocator; see kinit above.)
// With lab5 sharing this only drops one reference.
void
kfree(void *pa)
{
  kderef(pa);
}

// Add one more sharer of an allocated page.
void
kref_inc(void *pa)
{
  checkpa(pa, "kref_inc");
  acquire(&kmem.lock);
  ushort *c = &refcnt[PA2IDX(pa)];
  if (*c == 0)
    panic("kref_inc: free page");
  if (*c == 0xffff)
    panic("kref_inc: overflow");
  if (*c == 1)
    nshared++;
  (*c)++;
  release(&kmem.lock);
}

int
kref_get(void *pa)
{
  int n;

  checkpa(pa, "kref_get");
  acquire(&kmem.lock);
  n = refcnt[PA2IDX(pa)];
  release(&kmem.lock);
  return n;
}

// Number of physical pages currently shared (refcnt > 1).
uint64
kshared_pages(void)
{
  uint64 n;

  acquire(&kmem.lock);
  n = nshared;
  release(&kmem.lock);
  return n;
}

// Allocate one 4096-byte page of physical memory.
// Returns a pointer that the kernel can use.
// Returns 0 if the memory cannot be allocated.
void *
kalloc(void)
{
  struct run *r;

  acquire(&kmem.lock);
  r = take_free_page();
  if (r)
    refcnt[PA2IDX(r)] = 1;
  release(&kmem.lock);

  if (r)
    memset((char *)r, 5, PGSIZE); // fill with junk
  return (void *)r;
}
