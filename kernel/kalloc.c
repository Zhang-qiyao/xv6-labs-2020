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

struct ref_stru {
  struct spinlock lock;
  int cnt[PHYSTOP / PGSIZE];  // 引用计数
} ref;

void
kinit()
{
  initlock(&kmem.lock, "kmem");
  initlock(&ref.lock, "ref");
  freerange(end, (void*)PHYSTOP);
}

void
freerange(void *pa_start, void *pa_end)
{
  char *p;
  p = (char*)PGROUNDUP((uint64)pa_start);
  for(; p + PGSIZE <= (char*)pa_end; p += PGSIZE){
    ref.cnt[(uint64)p / PGSIZE] = 1;
    kfree(p);
  }
}

// Free the page of physical memory pointed at by v,
// which normally should have been returned by a
// call to kalloc().  (The exception is when
// initializing the allocator; see kinit above.)
// kfree: 把物理页 pa 归还给空闲链表 —— 但现在采用引用计数（COW）机制，
// 仅当“最后一个使用者”释放时才真正回收。
void
kfree(void *pa)
{
  struct run *r;

  // 1. 合法性检查：必须页对齐、在可用区间 [end, PHYSTOP) 内
  if(((uint64)pa % PGSIZE) != 0 || (char*)pa < end || (uint64)pa >= PHYSTOP)
    panic("kfree");

  // 2. 原子地减少引用计数
  acquire(&ref.lock);         // 保护 -- 操作
  if(--ref.cnt[(uint64)pa / PGSIZE] == 0){  // 减到 0 → 我是最后使用者
    release(&ref.lock);      // 先释放 ref.lock，避免锁层级反转

    r = (struct run*)pa;
    
    // 3. 真正回收：填充垃圾（便于抓悬空引用）并插回 kmem.freelist
    // Fill with junk to catch dangling refs.
    memset(pa, 1, PGSIZE);    // 调试用垃圾模式

    acquire(&kmem.lock);      // 操作空闲链表需要 kmem.lock
    r->next = kmem.freelist;
    kmem.freelist = r;
    release(&kmem.lock);
  }else{
     // 还有别的进程/页表在使用
    release(&ref.lock);       // 直接放锁走人，不回收物理页
  }
}

// Allocate one 4096-byte page of physical memory.
// Returns a pointer that the kernel can use.
// Returns 0 if the memory cannot be allocated.
void *
kalloc(void)
{
  struct run *r;

  acquire(&kmem.lock);  // 进入空闲链表临界区
  r = kmem.freelist;
  if(r){
    kmem.freelist = r->next; // 从链表中摘下空闲页
    
    /*---- 新增：引用计数初始化 ----*/
    acquire(&ref.lock);      // 保护 ref.cnt 数组
    ref.cnt[(uint64)r / PGSIZE] = 1;  // 新页第一次被使用，引用置 1
    release(&ref.lock);      // 释放引用计数锁
     /*---------------------------*/
  }

  release(&kmem.lock);  // 退出空闲链表临界区

  if(r)
    memset((char*)r, 5, PGSIZE); // fill with junk
  return (void*)r;
}


/* 查询给定页表项是否处于 COW 状态。
 * 返回 0 表示是 COW 页，-1 表示不是或无效。 */
int cowpage(pagetable_t pagetable, uint64 va) {
  if(va >= MAXVA)                       // 越界地址直接否定
    return -1;
  pte_t* pte = walk(pagetable, va, 0);
  if(pte == 0)
    return -1;
  if((*pte & PTE_V) == 0)
    return -1;
  return (*pte & PTE_F ? 0 : -1);       // PTE_F 为真即 COW
}

/* 处理一次写时复制：必要时分配新页、复制数据、重映射并更新引用计数。
 * 调用者保证 va 已页对齐。
 * 成功返回新页内核虚拟地址，失败返回 0。 */
void* cowalloc(pagetable_t pagetable, uint64 va) {
  if(va % PGSIZE != 0)
    return 0;

  uint64 pa = walkaddr(pagetable, va);  // // 读当前物理地址
  if(pa == 0)
    return 0;

  pte_t* pte = walk(pagetable, va, 0);  // 获取对应的PTE

  /* 仅剩一份引用：无需复制，就地升级权限即可 */
  if(krefcnt((char*)pa) == 1) {
    *pte |= PTE_W;    // 恢复写权限
    *pte &= ~PTE_F;   // 清除 COW 标记
    return (void*)pa;
  } else {
    /* 多份引用：需要完整复制 */
    char* mem = kalloc();
    if(mem == 0)
      return 0;

    // 复制旧内容
    memmove(mem, (char*)pa, PGSIZE);

    // 临时失效，防止 mappages 报警 remap
    *pte &= ~PTE_V;

    // 为新页面添加映射
    if(mappages(pagetable, va, PGSIZE, (uint64)mem, (PTE_FLAGS(*pte) | PTE_W) & ~PTE_F) != 0) {
      kfree(mem);      // 映射失败回滚
      *pte |= PTE_V;
      return 0;
    }

    // 旧页引用减一
    kfree((char*)PGROUNDDOWN(pa));
    return mem;
  }
}

/* 返回某物理地址当前被引用的次数；仅读，不加锁。 */
int krefcnt(void* pa) {
  return ref.cnt[(uint64)pa / PGSIZE];
}

/* 将指定物理页的引用计数加一；地址必须合法。
 * 成功返回 0，地址非法返回 -1。 */
int kaddrefcnt(void* pa) {
  if(((uint64)pa % PGSIZE) != 0 || (char*)pa < end || (uint64)pa >= PHYSTOP)
    return -1;
  acquire(&ref.lock);
  ++ref.cnt[(uint64)pa / PGSIZE];
  release(&ref.lock);
  return 0;
}
