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
} kmem[NCPU];

void
kinit()
{
  char lockname[8];   // 8字节缓冲：够放 "kmem_7\0"，最大 NCPU=8 时安全
  // 为每颗 CPU 初始化一把锁
  for(int i = 0;i < NCPU; i++){
    // 拼出带编号的名字，如 "kmem_0"
    snprintf(lockname, sizeof(lockname), "kmem_%d", i);
    // 真正初始化 spinlock，名字以“kmem”开头（实验硬性要求）
    initlock(&kmem[i].lock, lockname);
  }
  // 单核阶段调用，把所有空闲页挂到 CPU0 的 freelist
  freerange(end, (void*)PHYSTOP);
}

void
freerange(void *pa_start, void *pa_end)
{
  char *p;
  p = (char*)PGROUNDUP((uint64)pa_start);
  for(; p + PGSIZE <= (char*)pa_end; p += PGSIZE)
    kfree(p);
}

// Free the page of physical memory pointed at by v,
// which normally should have been returned by a
// call to kalloc().  (The exception is when
// initializing the allocator; see kinit above.)
void
kfree(void *pa)
{
  struct run *r;

  if(((uint64)pa % PGSIZE) != 0 || (char*)pa < end || (uint64)pa >= PHYSTOP)
    panic("kfree");

  // Fill with junk to catch dangling refs.
  memset(pa, 1, PGSIZE);

  r = (struct run*)pa;

  push_off();  // 关中断，确保 cpuid() 安全
  int id = cpuid(); //拿到当前 CPU 编号
  //只锁本地链表
  acquire(&kmem[id].lock);
  r->next = kmem[id].freelist;
  kmem[id].freelist = r;
  release(&kmem[id].lock);
  pop_off();  //恢复中断
}

// Allocate one 4096-byte page of physical memory.
// Returns a pointer that the kernel can use.
// Returns 0 if the memory cannot be allocated.
void *
kalloc(void)
{
  struct run *r;

  push_off(); // 关中断
  int id = cpuid(); // 拿到当前 CPU 编号
  acquire(&kmem[id].lock); // 只锁本地空闲链表
  r = kmem[id].freelist; // 尝试从本地摘一页
  //本地有页，直接头摘
  if(r)
    kmem[id].freelist = r->next;
  /* ===== “偷页”逻辑 ===== */
  else{
    int antid;  // 准备遍历其它 CPU
    // 遍历所有CPU的空闲列表
    for(antid = 0; antid < NCPU; ++antid) {
      if(antid == id) // 跳过自己，只偷别人
        continue;
      acquire(&kmem[antid].lock); // 单独锁目标 CPU 链表（最多同时一把锁）
      r = kmem[antid].freelist; // 看它是否有页
      if(r) {
        kmem[antid].freelist = r->next; // 有就偷一页
        release(&kmem[antid].lock); // 先放锁再跳出，保证从不双手锁
        break;
      }
      release(&kmem[antid].lock); // 没页也立刻放锁，试下一台
    }
  }
  release(&kmem[id].lock); // 统一释放本地锁（注意：偷页时本地锁一直拿着）
  pop_off();  //恢复中断

  if(r)
    memset((char*)r, 5, PGSIZE); // fill with junk
  return (void*)r; // 返回拿到的那一页；若全空则返回 0
}
