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

struct node
{
  struct buf *b_info;
  struct node *next;
};

char bcache_lock_names[BUCKETS][16];
struct spinlock hashtable_locks[BUCKETS];
struct node *hashtable[BUCKETS];

struct
{
  struct buf buf[NBUF]; // this is here to have on the stack all of the buffers
  struct node nodes[NBUF];
} bcache;

// blockno -> bucket
uint get_bucket(uint blockno)
{
  return blockno % BUCKETS;
}

// removes node from hashtable chain, must be called with appropriate lock
// i is hashtable index,
void node_remove(int i, struct node *entry)
{
  struct node *before;
  struct node *after;

  before = hashtable[i];
  // edge case if entry is first in list
  if (before == entry)
  {
    after = entry->next;

    // becomes first
    hashtable[i] = after;
  }
  else
  {
    while (before->next != entry)
    {
      before = before->next;
    }
    // now before is before entry
    after = entry->next;
    // remove from chain
    before->next = after;
  }
  entry->next = 0;
}

// adds entry to the end of the chain at index i
// must be holding appropriate lock
void node_add(int i, struct node *entry)
{
  struct node *before;

  before = hashtable[i];
  // edge case chain empty
  if (!before)
  {
    // assumes next is 0
    hashtable[i] = entry;
  }
  else
  {
    while (before->next)
    {
      before = before->next;
    }
    before->next = entry;
  }
}

void binit(void)
{
  struct node *node;
  struct node *curr;
  int i;

  for (i = 0; i < BUCKETS; i++)
  {
    snprintf(bcache_lock_names[i], sizeof(bcache_lock_names[i]), "bcache_%d", i);
    initlock(&hashtable_locks[i], bcache_lock_names[i]);
  }

  for (i = 0; i < NBUF; i++)
  {
    initsleeplock(&bcache.buf[i].lock, "buffer");
    // append skeleton node to hashtable
    node = &bcache.nodes[i];
    node->b_info = &bcache.buf[i];
    curr = hashtable[i % BUCKETS];
    if (!curr)
    {
      hashtable[i % BUCKETS] = node;
    }
    else
    {
      while (curr->next)
      {
        curr = curr->next;
      }
      curr->next = &bcache.nodes[i];
    }
  }
}

// Look through buffer cache for block on device dev.
// If not found, allocate a buffer.
// In either case, return locked buffer.
static struct buf *
bget(uint dev, uint blockno)
{
  struct buf *b;
  struct node *entry;
  int i;
  int bucket_num = get_bucket(blockno);

  acquire(&hashtable_locks[bucket_num]);

  // Is the block already cached?
  entry = hashtable[bucket_num];
  while (entry)
  {
    b = entry->b_info;
    if (b->dev == dev && b->blockno == blockno)
    {
      b->refcnt++;
      release(&hashtable_locks[bucket_num]);
      acquiresleep(&b->lock);
      return b;
    }
    entry = entry->next;
  }

  // Not cached.
  // Find a buffer with refcnt == 0
  for (i = 0; i < BUCKETS; i++)
  {
    entry = hashtable[i];

    // let's avoid deadlock, we will pick up the locks in order
    release(&hashtable_locks[bucket_num]);

    if (i < bucket_num)
    {
      acquire(&hashtable_locks[i]);
      acquire(&hashtable_locks[bucket_num]);
    }
    else if (i > bucket_num)
    {
      acquire(&hashtable_locks[bucket_num]);
      acquire(&hashtable_locks[i]);
    }
    else
    {
      acquire(&hashtable_locks[bucket_num]);
    }

    while (entry)
    {
      b = entry->b_info;
      if (b->refcnt == 0)
      {

        // first let's remove this from the chain and then we will insert
        // only if we move a bucket
        if (i != bucket_num)
        {
          node_remove(i, entry);
          node_add(get_bucket(blockno), entry);
        }

        b->dev = dev;
        b->blockno = blockno;
        b->valid = 0;
        b->refcnt = 1;
        release(&hashtable_locks[bucket_num]);
        if (i != bucket_num)
        {
          release(&hashtable_locks[i]);
        }
        acquiresleep(&b->lock);
        return b;
      }

      entry = entry->next;
    }
    // finished with this chain
    if (i != bucket_num)
    {
      release(&hashtable_locks[i]);
    }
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
void brelse(struct buf *b)
{
  int bucket_num;
  uint blockno = b->blockno;
  bucket_num = get_bucket(blockno);

  if (!holdingsleep(&b->lock))
    panic("brelse");

  releasesleep(&b->lock);

  acquire(&hashtable_locks[bucket_num]);
  b->refcnt--;
  release(&hashtable_locks[bucket_num]);
}

void bpin(struct buf *b)
{
  int bucket_num;
  uint blockno = b->blockno;
  bucket_num = get_bucket(blockno);

  acquire(&hashtable_locks[bucket_num]);
  b->refcnt++;
  release(&hashtable_locks[bucket_num]);
}

void bunpin(struct buf *b)
{
  int bucket_num;
  uint blockno = b->blockno;
  bucket_num = get_bucket(blockno);

  acquire(&hashtable_locks[bucket_num]);
  b->refcnt--;
  release(&hashtable_locks[bucket_num]);
}
