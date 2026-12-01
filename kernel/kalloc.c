// Physical memory allocator, for user processes,
// kernel stacks, page-table pages,
// and pipe buffers. Allocates whole 4096-byte pages.

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "riscv.h"
#include "defs.h"

void freerange(void *pa_start, void *pa_end);

extern char end[]; // first address after kernel.
                   // defined by kernel.ld.

struct run {
  struct run *next;
};

struct {
  struct spinlock lock;
  struct run *freelist;
} kmem;

// Copy-on-write fork lets several page tables map the same physical page,
// so each page carries a count of the references to it. kfree() returns a
// page to the free list only when its count drops to zero.
//
// kinit() hands out pages between end[] and PHYSTOP, all above KERNBASE.
// The array therefore needs one slot per page in [KERNBASE, PHYSTOP) and is
// indexed by (pa - KERNBASE) / PGSIZE, which is pa / PGSIZE shifted so the
// unused addresses below KERNBASE take no space.
#define NREFPAGES      ((PHYSTOP - KERNBASE) / PGSIZE)
#define PA2REFIDX(pa)  (((uint64)(pa) - KERNBASE) / PGSIZE)

struct {
  struct spinlock lock; // fork, exit and page faults on other CPUs update counts
  int count[NREFPAGES];
} kref;

static void
checkpa(void *pa, char *who)
{
  if (((uint64)pa % PGSIZE) != 0 || (char *)pa < end || (uint64)pa >= PHYSTOP)
    panic(who);
}

void
kinit()
{
  initlock(&kmem.lock, "kmem");
  initlock(&kref.lock, "kref");
  freerange(end, (void *)PHYSTOP);
}

void
freerange(void *pa_start, void *pa_end)
{
  char *p;
  p = (char *)PGROUNDUP((uint64)pa_start);
  for (; p + PGSIZE <= (char *)pa_end; p += PGSIZE) {
    // kfree() drops one reference, so start each page at one.
    kref.count[PA2REFIDX(p)] = 1;
    kfree(p);
  }
}

// Drop one reference to the page of physical memory pointed at by pa,
// and free the page when no references remain. pa normally should have
// been returned by a call to kalloc(). (The exception is when
// initializing the allocator; see kinit above.)
void
kfree(void *pa)
{
  struct run *r;
  int count;

  checkpa(pa, "kfree");

  acquire(&kref.lock);
  count = --kref.count[PA2REFIDX(pa)];
  release(&kref.lock);
  if (count < 0)
    panic("kfree: refcount");
  if (count > 0)
    return; // another page table still maps this page

  // Fill with junk to catch dangling refs.
  memset(pa, 1, PGSIZE);

  r = (struct run *)pa;

  acquire(&kmem.lock);
  r->next = kmem.freelist;
  kmem.freelist = r;
  release(&kmem.lock);
}

// Allocate one 4096-byte page of physical memory.
// Returns a pointer that the kernel can use.
// Returns 0 if the memory cannot be allocated.
void *
kalloc(void)
{
  struct run *r;

  acquire(&kmem.lock);
  r = kmem.freelist;
  if (r)
    kmem.freelist = r->next;
  release(&kmem.lock);

  if (r) {
    memset((char *)r, 5, PGSIZE); // fill with junk
    // The page is off the free list, so no other CPU can touch its count.
    acquire(&kref.lock);
    kref.count[PA2REFIDX(r)] = 1;
    release(&kref.lock);
  }
  return (void *)r;
}

// Record one more page table mapping of the page at pa (used by fork).
void
krefinc(void *pa)
{
  checkpa(pa, "krefinc");
  acquire(&kref.lock);
  if (kref.count[PA2REFIDX(pa)] < 1)
    panic("krefinc: free page");
  kref.count[PA2REFIDX(pa)]++;
  release(&kref.lock);
}

// Return the number of references to the page at pa.
int
krefcount(void *pa)
{
  int count;

  checkpa(pa, "krefcount");
  acquire(&kref.lock);
  count = kref.count[PA2REFIDX(pa)];
  release(&kref.lock);
  return count;
}
