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

struct run
{
  struct run *next;
};

typedef struct
{
  struct spinlock lock;
  struct run *freelist;
} kmem;

char lock_names[NCPU][16];
kmem kmem_locks[NCPU]; // lock per cpu

// needs to be called while holding the lock for the relevant cpu
int freelist_len(struct run *freelist)
{
  int count = 0;

  while (freelist)
  {
    freelist = freelist->next;
    count++;
  }

  return count;
}

void kinit()
{
  int i;

  for (i = 0; i < NCPU; i++)
  {
    snprintf(lock_names[i], sizeof(lock_names[i]), "kmem_%d", i);
    initlock(&kmem_locks[i].lock, lock_names[i]);
  }
  freerange(end, (void *)PHYSTOP);
}

void freerange(void *pa_start, void *pa_end)
{
  char *p;
  p = (char *)PGROUNDUP((uint64)pa_start);
  for (; p + PGSIZE <= (char *)pa_end; p += PGSIZE)
    kfree(p);
}

// Free the page of physical memory pointed at by pa,
// which normally should have been returned by a
// call to kalloc().  (The exception is when
// initializing the allocator; see kinit above.)
void kfree(void *pa)
{
  struct run *r;
  int cpu_id;
  kmem *kmem;

  if (((uint64)pa % PGSIZE) != 0 || (char *)pa < end || (uint64)pa >= PHYSTOP)
    panic("kfree");

  // Fill with junk to catch dangling refs.
  memset(pa, 1, PGSIZE);

  r = (struct run *)pa;

  push_off();
  cpu_id = cpuid();
  pop_off();
  kmem = &kmem_locks[cpu_id];

  acquire(&kmem->lock);
  r->next = kmem->freelist;
  kmem->freelist = r;
  release(&kmem->lock);
}

// Allocate one 4096-byte page of physical memory.
// Returns a pointer that the kernel can use.
// Returns 0 if the memory cannot be allocated.
void *
kalloc(void)
{
  struct run *r;
  int cpu_id;
  kmem *kmem;
  int next_cpu_id;
  int free_list_length;
  int steal_count;

  push_off();
  cpu_id = cpuid();
  pop_off();
  kmem = &kmem_locks[cpu_id];

  acquire(&kmem->lock);
  r = kmem->freelist;
  if (r)
    kmem->freelist = r->next;
  else
  {
    // let's steal from the next cpu that has memory
    // need to aquire his lock, to avoid deadlock we will make sure they aqcquire in the same order
    // so we will drop our lock and pick up both in order
    next_cpu_id = (cpu_id + 1) % NCPU;
    while (next_cpu_id != cpu_id)
    {
      release(&kmem->lock); // release
      // pick up in ascending order
      if (cpu_id < next_cpu_id)
      {
        acquire(&kmem->lock);
        acquire(&kmem_locks[next_cpu_id].lock);
      }
      else
      {
        acquire(&kmem_locks[next_cpu_id].lock);
        acquire(&kmem->lock);
      }

      // now we got both locks
      free_list_length = freelist_len(kmem_locks[next_cpu_id].freelist);
      if (free_list_length > 1) // steal only if he has more than one free page
      {
        // let's take half
        steal_count = free_list_length / 2; // rounds down
        kmem->freelist = kmem_locks[next_cpu_id].freelist;

        while (steal_count > 1)
        {
          kmem_locks[next_cpu_id].freelist = kmem_locks[next_cpu_id].freelist->next;
          steal_count--;
        }
        // handle last
        r = kmem_locks[next_cpu_id].freelist;
        kmem_locks[next_cpu_id].freelist = r->next;
        r->next = 0; // disconnect the two lists
      }

      release(&kmem_locks[next_cpu_id].lock);

      if (kmem->freelist) // if we have stolen then stop
      {
        break;
      }
      next_cpu_id = (next_cpu_id + 1) % NCPU;
    }
    // check again if r exists becasue maybe we stole
    r = kmem->freelist;
    if (r)
      kmem->freelist = r->next;
  }

  release(&kmem->lock);

  if (r)
    memset((char *)r, 5, PGSIZE); // fill with junk
  return (void *)r;
}
