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

#define NBUCKET 13                // 素数桶，降低哈希冲突
#define HASH(id) (id % NBUCKET)   // 宏：块号 -> 桶下标

/* 一个桶 = 一条局部 LRU 链表 + 一把局部锁 */
struct hashbuf {
  struct buf head;       // 本桶自己的 LRU 头，替代原来的全局 head
  struct spinlock lock;  // 本桶自己的锁，替代原来的全局 bcache.lock
};

/* 全局 bcache 现在只保存“所有缓存槽”和“桶数组” */
struct {
  //struct spinlock lock;           // ← 删除，热点锁拆成 13 把桶锁
  struct buf buf[NBUF];             // 缓存槽本身不动
  struct hashbuf buckets[NBUCKET];  // 新增：13 个桶，每个桶自带链表头+锁

  // Linked list of all buffers, through prev/next.
  // Sorted by how recently the buffer was used.
  // head.next is most recent, head.prev is least.

  //struct buf head;                // ← 删除，LRU 头下沉到每个桶里
} bcache;

void
binit(void)
{
  struct buf *b;
  char lockname[16]; //用来生成 "bcache_0"..."bcache_12"

  /* 1. 删掉全局锁初始化 —— 因为再也没有 bcache.lock 了 */

  /* 2. 批量初始化 13 把桶锁，名字必须以 "bcache" 开头 */
  for(int i = 0; i < NBUCKET; ++i){
    snprintf(lockname, sizeof(lockname), "bcache_%d", i);
    initlock(&bcache.buckets[i].lock, lockname);

    /* 3. 把每个桶的局部 LRU 链表初始化为空循环链 */
    bcache.buckets[i].head.prev = &bcache.buckets[i].head;
    bcache.buckets[i].head.next = &bcache.buckets[i].head;
  }

   /* 4. 链表挂法不变，但“全局头”换成“bucket 0 的局部头”
   *    启动阶段先集中放 bucket 0，保证系统立即可用；
   *    运行时 bget 会根据 HASH(dev+blockno) 把它们迁到正确桶 */
  for(b = bcache.buf; b < bcache.buf+NBUF; b++){
    b->next = bcache.buckets[0].head.next;
    b->prev = &bcache.buckets[0].head;
    initsleeplock(&b->lock, "buffer");
    bcache.buckets[0].head.next->prev = b;
    bcache.buckets[0].head.next = b;
  }
}

// Look through buffer cache for block on device dev.
// If not found, allocate a buffer.
// In either case, return locked buffer.
static struct buf*
bget(uint dev, uint blockno)
{
  struct buf *b;

  /* 算哈希桶，只锁对应桶，快速路径不再全局串行 */
  int bid = HASH(blockno);
  acquire(&bcache.buckets[bid].lock);

  /* 在本桶局部链里查找是否已缓存 */
  // Is the block already cached?
  for(b = bcache.buckets[bid].head.next; b != &bcache.buckets[bid].head; b = b->next){
    if(b->dev == dev && b->blockno == blockno){
      b->refcnt++; // 命中：引用计数先加

      /* 命中也要更新时间戳，保证 LRU 准确 */
      acquire(&tickslock);
      b->timestamp = ticks;
      release(&tickslock);

      release(&bcache.buckets[bid].lock); // 快速路径：只持桶锁即返回
      acquiresleep(&b->lock);
      return b; // 快速返回
    }
  }

  /* 本桶未命中，进入“串行化回收” */
  // Not cached.
  b = 0;
  struct buf* tmp;

  // 按固定顺序遍历所有桶（本桶→bid+1→…→bid-1），防止死锁
   for(int i = bid, cycle = 0; cycle != NBUCKET; i = (i + 1) % NBUCKET) {
    ++cycle;
    // 如果遍历到当前桶，则不再重复拿锁；否则按顺序拿外桶锁
    if(i != bid) {
      if(!holding(&bcache.buckets[i].lock))
        acquire(&bcache.buckets[i].lock);
      else
        continue; // 已持有则跳过，避免“自己等自己”
    }

    // 在桶 i 内找 refcnt==0 且 timestamp 最小的牺牲块
    for(tmp = bcache.buckets[i].head.next; tmp != &bcache.buckets[i].head; tmp = tmp->next)
      // 使用时间戳进行LRU算法，而不是根据结点在链表中的位置
      if(tmp->refcnt == 0 && (b == 0 || tmp->timestamp < b->timestamp))
        b = tmp;

    if(b) {
      // 如果是从其他散列桶窃取的，则将其以头插法插入到当前桶
      if(i != bid) {
        b->next->prev = b->prev;
        b->prev->next = b->next;
        release(&bcache.buckets[i].lock); // 先放旧桶锁，顺序固定防死锁

        b->next = bcache.buckets[bid].head.next;
        b->prev = &bcache.buckets[bid].head;
        bcache.buckets[bid].head.next->prev = b;
        bcache.buckets[bid].head.next = b;
      }

      // 初始化新块元数据
      b->dev = dev;
      b->blockno = blockno;
      b->valid = 0;
      b->refcnt = 1;

      // 刚分配也算“被使用”，更新时间戳
      acquire(&tickslock);
      b->timestamp = ticks;
      release(&tickslock);

      release(&bcache.buckets[bid].lock);
      acquiresleep(&b->lock);
      return b; // 成功返回
    } else {
      // 在当前散列桶中未找到，则直接释放锁
      if(i != bid)
        release(&bcache.buckets[i].lock);
    }
  }

  panic("bget: no buffers");
}

// Return a locked buf with the contents of the indicated block.
struct buf*
bread(uint dev, uint blockno)
{
  struct buf *b;

  b = bget(dev, blockno);
  if(!b->valid) {
    virtio_disk_rw(b, 0);
    b->valid = 1;
  }
  return b;
}

// Write b's contents to disk.  Must be locked.
void
bwrite(struct buf *b)
{
  if(!holdingsleep(&b->lock))
    panic("bwrite");
  virtio_disk_rw(b, 1);
}

// Release a locked buffer.
// Move to the head of the most-recently-used list.
void
brelse(struct buf *b)
{
  if(!holdingsleep(&b->lock))
    panic("brelse");

  /* 计算哈希桶，决定待会要拿哪把细粒度锁 */
  int bid = HASH(b->blockno);

  releasesleep(&b->lock);

  /* 删掉全局锁，改为只锁对应桶，并发度瞬间提高 13 倍 */
  acquire(&bcache.buckets[bid].lock);
  b->refcnt--;       // 引用计数仍要原子减

  /* 整个 if (refcnt==0) 头插 LRU 被砍掉，换成一行时间戳写：
   * 以后 bget 只需扫描 timestamp 最小即可，无需维护链表顺序 */

  //更新时间戳
  acquire(&tickslock);  // ticks 是全局 32-bit，需要短暂锁
  b->timestamp = ticks;
  release(&tickslock);
  
  release(&bcache.buckets[bid].lock);
}

void
bpin(struct buf *b) {
  int bid = HASH(b->blockno);
  acquire(&bcache.buckets[bid].lock);
  b->refcnt++;
  release(&bcache.buckets[bid].lock);
}

void
bunpin(struct buf *b) {
  int bid = HASH(b->blockno);
  acquire(&bcache.buckets[bid].lock);
  b->refcnt--;
  release(&bcache.buckets[bid].lock);
}


