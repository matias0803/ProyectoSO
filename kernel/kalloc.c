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

// contador de referencias por página
struct {
  struct spinlock lock;
  int count[(PHYSTOP - KERNBASE) / PGSIZE]; // tamaño es la cantidad de páginas en memoria
} refcount;

void
kinit()
{
  initlock(&kmem.lock, "kmem");
  initlock(&refcount.lock, "refcount");
  freerange(end, (void *)PHYSTOP);
}

void
freerange(void *pa_start, void *pa_end)
{
  char *p;
  p = (char *)PGROUNDUP((uint64)pa_start);
  for (; p + PGSIZE <= (char *)pa_end; p += PGSIZE) {
    acquire(&refcount.lock);
    // cambiar contador de referencias a 1, kfree() lo cambiará a 0
    refcount.count[((uint64)p - KERNBASE) / PGSIZE] = 1; // la fórmula transforma la dirección al índice de count[]
    release(&refcount.lock);
    kfree(p);
  }
}

// Free the page of physical memory pointed at by pa,
// which normally should have been returned by a
// call to kalloc().  (The exception is when
// initializing the allocator; see kinit above.)
void
kfree(void *pa)
{
  struct run *r;
  int remaining;

  if (((uint64)pa % PGSIZE) != 0 || (char *)pa < end || (uint64)pa >= PHYSTOP)
    panic("kfree");

  // Cambio verifica referencias bajo el lock
  uint64 index = ((uint64)pa - KERNBASE) / PGSIZE;
  acquire(&refcount.lock);
  if (refcount.count[index] <= 0)
    panic("kfree: invalid reference count");
  remaining = --refcount.count[index];
  release(&refcount.lock);
  if (remaining != 0)
    return;

  // Cambio libera la pagina al llegar a cero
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
    acquire(&refcount.lock);
    refcount.count[((uint64)r - KERNBASE) / PGSIZE] = 1; // asignar 1 referencia a la nueva página
    // Cambio libera el lock correcto
    release(&refcount.lock);
  }
  return (void *)r;
}

// Cambio unifica el nombre de la funcion
void
kref_inc(void *pa)
{
  acquire(&refcount.lock);
  refcount.count[((uint64)pa - KERNBASE) / PGSIZE]++;
  release(&refcount.lock);
}
