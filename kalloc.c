// Physical memory allocator, intended to allocate
// memory for user processes, kernel stacks, page table pages,
// and pipe buffers. Allocates 4096-byte pages.

#include "types.h"
#include "defs.h"
#include "param.h"
#include "memlayout.h"
#include "mmu.h"
#include "spinlock.h"
#include "faultstats.h"

void freerange(void *vstart, void *vend);
extern char end[]; // first address after kernel loaded from ELF file
                   // defined by the kernel linker script in kernel.ld

struct run {
  struct run *next;
};

struct {
  struct spinlock lock;
  int use_lock;
  struct run *freelist;
} kmem;

static struct spinlock statslock;
static struct faultstats kernelstats;

void
faultstats_page_fault(void)
{
  acquire(&statslock);
  kernelstats.page_faults++;
  release(&statslock);
}

void
faultstats_disk_read(void)
{
  acquire(&statslock);
  kernelstats.disk_reads++;
  release(&statslock);
}

void
faultstats_record_mapping(uint mapped, uint around)
{
  acquire(&statslock);
  kernelstats.pages_mapped += mapped;
  kernelstats.fault_around_pages += around;
  release(&statslock);
}

void
faultstats_alloc_failure(void)
{
  acquire(&statslock);
  kernelstats.alloc_failures++;
  release(&statslock);
}

void
faultstats_reset(void)
{
  acquire(&statslock);
  memset(&kernelstats, 0, sizeof(kernelstats));
  release(&statslock);
}

void
faultstats_snapshot(struct faultstats *stats)
{
  acquire(&statslock);
  *stats = kernelstats;
  release(&statslock);
}

// Initialization happens in two phases.
// 1. main() calls kinit1() while still using entrypgdir to place just
// the pages mapped by entrypgdir on free list.
// 2. main() calls kinit2() with the rest of the physical pages
// after installing a full page table that maps them on all cores.
void
kinit1(void *vstart, void *vend)
{
  initlock(&kmem.lock, "kmem");
  initlock(&statslock, "faultstats");
  memset(&kernelstats, 0, sizeof(kernelstats));
  kmem.use_lock = 0;
  freerange(vstart, vend);
}

void
kinit2(void *vstart, void *vend)
{
  freerange(vstart, vend);
  kmem.use_lock = 1;
}

void
freerange(void *vstart, void *vend)
{
  char *p;
  p = (char*)PGROUNDUP((uint)vstart);
  for(; p + PGSIZE <= (char*)vend; p += PGSIZE)
    kfree(p);
}
//PAGEBREAK: 21
// Free the page of physical memory pointed at by v,
// which normally should have been returned by a
// call to kalloc().  (The exception is when
// initializing the allocator; see kinit above.)
void
kfree(char *v)
{
  struct run *r;

  if((uint)v % PGSIZE || v < end || V2P(v) >= PHYSTOP)
    panic("kfree");

  // Fill with junk to catch dangling refs.
  memset(v, 1, PGSIZE);

  if(kmem.use_lock)
    acquire(&kmem.lock);
  r = (struct run*)v;
  r->next = kmem.freelist;
  kmem.freelist = r;
  if(kmem.use_lock)
    release(&kmem.lock);
}

// Allocate one 4096-byte page of physical memory.
// Returns a pointer that the kernel can use.
// Returns 0 if the memory cannot be allocated.
char*
kalloc(void)
{
  struct run *r;

  if(kmem.use_lock)
    acquire(&kmem.lock);
  r = kmem.freelist;
  if(r)
    kmem.freelist = r->next;
  if(kmem.use_lock)
    release(&kmem.lock);
  if(r == 0)
    faultstats_alloc_failure();
  return (char*)r;
}

