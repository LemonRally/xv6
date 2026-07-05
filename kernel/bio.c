// Buffer cache.
//
// The buffer cache is a linked list of buf structures holding
// cached copies of disk block contents.  Caching disk blocks
// in memory reduces the number of disk reads and also provides
// a synchronization point for disk blocks used by multiple processes.
//
// Interface:
// * To get a buffer for a particular disk block, call bread.
// * After changing buffer data, call bwrite to write it to disk.
// * When done with the buffer, call brelse.
// * Do not use the buffer after calling brelse.
// * Only one process at a time can use a buffer,
//     so do not keep them longer than necessary.

#include "types.h"
#include "param.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "riscv.h"
#include "defs.h"
#include "fs.h"
#include "buf.h"

#define BUCKETS 13

typedef struct node
{
  struct buf *buf_info;
  struct node *next;
} hashtable_node;

typedef struct
{
  hashtable_node *head;
} hashtable_entry;

struct
{
  hashtable_entry entries[BUCKETS];
  struct spinlock locks[BUCKETS];
} hashtable;

char bcache_lock_names[BUCKETS][16];

uint hash(uint x)
{
  x = ((x >> 16) ^ x) * 0x45d9f3bu;
  x = ((x >> 16) ^ x) * 0x45d9f3bu;
  x = (x >> 16) ^ x;
  return x;
}

// blockno -> bucket
uint get_bucket(uint blockno)
{
  return hash(blockno) % BUCKETS;
}

void binit(void)
{
  int i;

  for (i = 0; i < BUCKETS; i++)
  {
    snprintf(bcache_lock_names[i], sizeof(bcache_lock_names[i]), "bcache_%d", i);
    initlock(&hashtable.locks[i], bcache_lock_names[i]);
  }
}

// Look through buffer cache for block on device dev.
// If not found, allocate a buffer.
// In either case, return locked buffer.
static struct buf *
bget(uint dev, uint blockno)
{
  struct buf *b;
  hashtable_node *curr;
  hashtable_entry entry;
  int i;
  int bucket_num = get_bucket(blockno);

  acquire(&hashtable.locks[bucket_num]);

  // Is the block already cached?
  curr = hashtable.entries[bucket_num].head;
  while (curr)
  {
    b = curr->buf_info;

    if (b->dev == dev && b->blockno == blockno)
    {
      b = curr->buf_info;

      b->refcnt++;
      release(&hashtable.locks[bucket_num]);
      acquiresleep(&b->lock);
      return b;
    }
    curr = curr->next;
  }

  // Not cached.
  // Find a buffer with refcnt == 0
  for (i = 0; i < BUCKETS; i++)
  {
    entry = hashtable.entries[i];
    curr = entry.head;

    // let's avoid deadlock, we will pick up the locks in order
    if (i != bucket_num)
    {
      acquire(&hashtable.locks[i]);
    }

    while (curr)
    {
      b = curr->buf_info;

      if (b->refcnt == 0)
      {
        b->dev = dev;
        b->blockno = blockno;
        b->valid = 0;
        b->refcnt = 1;
        release(&hashtable.locks[bucket_num]);
        if (i != bucket_num)
        {
          release(&hashtable.locks[i]);
        }
        acquiresleep(&b->lock);
        return b;
      }

      curr = curr->next;
    }
    release(&hashtable.locks[i]);
  }
  panic("bget: no buffers");
}

// Return a locked buf with the contents of the indicated block.
struct buf *
bread(uint dev, uint blockno)
{
  struct buf *b;

  b = bget(dev, blockno);
  if (!b->valid)
  {
    virtio_disk_rw(b, 0);
    b->valid = 1;
  }
  return b;
}

// Write b's contents to disk.  Must be locked.
void bwrite(struct buf *b)
{
  if (!holdingsleep(&b->lock))
    panic("bwrite");
  virtio_disk_rw(b, 1);
}

// Release a locked buffer.
// Move to the head of the most-recently-used list.
void brelse(struct buf *b)
{
  int bucket_num;
  uint blockno = b->blockno;
  bucket_num = get_bucket(blockno);

  if (!holdingsleep(&b->lock))
    panic("brelse");

  releasesleep(&b->lock);

  acquire(&hashtable.locks[bucket_num]);

  b->refcnt--;
  if (b->refcnt == 0)
  {
    // no one is waiting for it.
    b->next->prev = b->prev;
    b->prev->next = b->next;
  }

  release(&hashtable.locks[bucket_num]);
}

void bpin(struct buf *b)
{
  int bucket_num;
  uint blockno = b->blockno;
  bucket_num = get_bucket(blockno);

  acquire(&hashtable.locks[bucket_num]);
  b->refcnt++;
  release(&hashtable.locks[bucket_num]);
}

void bunpin(struct buf *b)
{
  int bucket_num;
  uint blockno = b->blockno;
  bucket_num = get_bucket(blockno);

  acquire(&hashtable.locks[bucket_num]);
  b->refcnt--;
  release(&hashtable.locks[bucket_num]);
}
