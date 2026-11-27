#include "param.h"
#include "types.h"
#include "memlayout.h"
#include "elf.h"
#include "riscv.h"
#include "defs.h"
#include "spinlock.h"
#include "proc.h"
#include "fs.h"

/*
 * Tabla de paginas del kernel
 */
pagetable_t kernel_pagetable;

extern char etext[]; // El enlazador ubica etext al final del codigo del kernel

extern char trampoline[]; // Codigo ensamblador del trampolin

// Crea una tabla de paginas con mapeo directo para el kernel
pagetable_t
kvmmake(void)
{
  pagetable_t kpgtbl;

  kpgtbl = (pagetable_t)kalloc();
  memset(kpgtbl, 0, PGSIZE);

  // Registros de la UART
  kvmmap(kpgtbl, UART0, UART0, PGSIZE, PTE_R | PTE_W);

  // Interfaz del disco VirtIO con registros mapeados en memoria
  kvmmap(kpgtbl, VIRTIO0, VIRTIO0, PGSIZE, PTE_R | PTE_W);

  // Controlador de interrupciones PLIC
  kvmmap(kpgtbl, PLIC, PLIC, 0x4000000, PTE_R | PTE_W);

  // Mapea el codigo del kernel como ejecutable y de solo lectura
  kvmmap(kpgtbl, KERNBASE, KERNBASE, (uint64)etext - KERNBASE, PTE_R | PTE_X);

  // Mapea los datos del kernel y la memoria fisica que utiliza
  kvmmap(kpgtbl, (uint64)etext, (uint64)etext, PHYSTOP - (uint64)etext,
         PTE_R | PTE_W);

  // Mapea el trampolin para la entrada y salida de excepciones
  // Usa la direccion virtual mas alta del kernel
  kvmmap(kpgtbl, TRAMPOLINE, (uint64)trampoline, PGSIZE, PTE_R | PTE_X);

  // Reserva y mapea una pila del kernel para cada proceso
  proc_mapstacks(kpgtbl);

  return kpgtbl;
}

// Agrega un mapeo a la tabla de paginas del kernel
// Se usa durante el arranque
// Conserva el estado de la TLB y el estado de la paginacion
void
kvmmap(pagetable_t kpgtbl, uint64 va, uint64 pa, uint64 sz, int perm)
{
  if (mappages(kpgtbl, va, sz, pa, perm) != 0)
    panic("kvmmap");
}

// Inicializa la tabla de paginas del kernel que comparten las CPU
void
kvminit(void)
{
  kernel_pagetable = kvmmake();
}

// Carga en la CPU actual la tabla de paginas del kernel
// Habilita la paginacion
void
kvminithart()
{
  // Espera que terminen las escrituras previas en la tabla de paginas
  sfence_vma();

  w_satp(MAKE_SATP(kernel_pagetable));

  // Invalida las entradas antiguas de la TLB
  sfence_vma();
}

// Devuelve la direccion de la PTE en la tabla de paginas
// Busca la entrada que corresponde a la direccion virtual va
// Si alloc es distinto de cero crea las tablas necesarias
//
// El esquema RISC V Sv39 usa tres niveles de tablas de paginas
// Cada tabla contiene 512 entradas de 64 bits
// Una direccion virtual de 64 bits se divide en cinco campos
// Los bits 39 a 63 deben ser cero
// Los bits 30 a 38 indican el indice del nivel 2
// Los bits 21 a 29 indican el indice del nivel 1
// Los bits 12 a 20 indican el indice del nivel 0
// Los bits 0 a 11 indican el desplazamiento dentro de la pagina
pte_t *
walk(pagetable_t pagetable, uint64 va, int alloc)
{
  if (va >= MAXVA)
    panic("walk");

  for (int level = 2; level > 0; level--) {
    pte_t *pte = &pagetable[PX(level, va)];
    if (*pte & PTE_V) {
      pagetable = (pagetable_t)PTE2PA(*pte);
    } else {
      if (!alloc || (pagetable = (pde_t *)kalloc()) == 0)
        return 0;
      memset(pagetable, 0, PGSIZE);
      *pte = PA2PTE(pagetable) | PTE_V;
    }
  }
  return &pagetable[PX(0, va)];
}

// Busca la direccion fisica que corresponde a una direccion virtual
// Devuelve cero si la direccion no esta mapeada
// Solo consulta paginas de usuario
uint64
walkaddr(pagetable_t pagetable, uint64 va)
{
  pte_t *pte;
  uint64 pa;

  if (va >= MAXVA)
    return 0;

  pte = walk(pagetable, va, 0);
  if (pte == 0)
    return 0;
  if ((*pte & PTE_V) == 0)
    return 0;
  if ((*pte & PTE_U) == 0)
    return 0;
  pa = PTE2PA(*pte);
  return pa;
}

// Crea entradas para las direcciones virtuales a partir de va
// Las entradas apuntan a las direcciones fisicas a partir de pa
// La direccion va y el tamano deben estar alineados al tamano de pagina
// Devuelve cero si tiene exito
// Devuelve menos uno si walk no logra reservar una tabla de paginas
int
mappages(pagetable_t pagetable, uint64 va, uint64 size, uint64 pa, int perm)
{
  uint64 a, last;
  pte_t *pte;

  if ((va % PGSIZE) != 0)
    panic("mappages: va not aligned");

  if ((size % PGSIZE) != 0)
    panic("mappages: size not aligned");

  if (size == 0)
    panic("mappages: size");

  a = va;
  last = va + size - PGSIZE;
  for (;;) {
    if ((pte = walk(pagetable, a, 1)) == 0)
      return -1;
    if (*pte & PTE_V)
      panic("mappages: remap");
    *pte = PA2PTE(pa) | perm | PTE_V;
    if (a == last)
      break;
    a += PGSIZE;
    pa += PGSIZE;
  }
  return 0;
}

// Crea una tabla de paginas de usuario vacia
// Devuelve cero si falta memoria
pagetable_t
uvmcreate()
{
  pagetable_t pagetable;
  pagetable = (pagetable_t)kalloc();
  if (pagetable == 0)
    return 0;
  memset(pagetable, 0, PGSIZE);
  return pagetable;
}

// Elimina npages mapeos a partir de va
// La direccion va debe estar alineada y se omiten los mapeos ausentes
// Libera la memoria fisica si se solicita
void
uvmunmap(pagetable_t pagetable, uint64 va, uint64 npages, int do_free)
{
  uint64 a;
  pte_t *pte;

  if ((va % PGSIZE) != 0)
    panic("uvmunmap: not aligned");

  for (a = va; a < va + npages * PGSIZE; a += PGSIZE) {
    if ((pte = walk(pagetable, a, 0)) == 0) // Omite las entradas hoja que no existen
      continue;
    if ((*pte & PTE_V) == 0) // Omite las paginas fisicas sin asignar
      continue;
    if (do_free) {
      uint64 pa = PTE2PA(*pte);
      kfree((void *)pa);
    }
    *pte = 0;
  }
}

// Reserva entradas y memoria fisica para aumentar el tamano del proceso
// El nuevo tamano puede estar desalineado y se devuelve cero si falla
uint64
uvmalloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz, int xperm)
{
  char *mem;
  uint64 a;

  if (newsz < oldsz)
    return oldsz;

  oldsz = PGROUNDUP(oldsz);
  for (a = oldsz; a < newsz; a += PGSIZE) {
    mem = kalloc();
    if (mem == 0) {
      uvmdealloc(pagetable, a, oldsz);
      return 0;
    }
    memset(mem, 0, PGSIZE);
    if (mappages(pagetable, a, PGSIZE, (uint64)mem, PTE_R | PTE_U | xperm) !=
        0) {
      kfree(mem);
      uvmdealloc(pagetable, a, oldsz);
      return 0;
    }
  }
  return newsz;
}

// Libera paginas de usuario para reducir el tamano del proceso
// Los tamanos pueden estar desalineados y el nuevo puede superar al anterior
// El tamano anterior puede superar el tamano real del proceso
// Devuelve el nuevo tamano del proceso
uint64
uvmdealloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz)
{
  if (newsz >= oldsz)
    return oldsz;

  if (PGROUNDUP(newsz) < PGROUNDUP(oldsz)) {
    int npages = (PGROUNDUP(oldsz) - PGROUNDUP(newsz)) / PGSIZE;
    uvmunmap(pagetable, PGROUNDUP(newsz), npages, 1);
  }

  return newsz;
}

// Libera recursivamente las tablas de paginas
// Requiere que se hayan eliminado todos los mapeos hoja
void
freewalk(pagetable_t pagetable)
{
  // Cada tabla de paginas tiene 512 entradas
  for (int i = 0; i < 512; i++) {
    pte_t pte = pagetable[i];
    if ((pte & PTE_V) && (pte & (PTE_R | PTE_W | PTE_X)) == 0) {
      // Esta entrada apunta a una tabla del nivel inferior
      uint64 child = PTE2PA(pte);
      freewalk((pagetable_t)child);
      pagetable[i] = 0;
    } else if (pte & PTE_V) {
      panic("freewalk: leaf");
    }
  }
  kfree((void *)pagetable);
}

// Libera las paginas de memoria de usuario
// Luego libera las tablas de paginas
void
uvmfree(pagetable_t pagetable, uint64 sz)
{
  if (sz > 0)
    uvmunmap(pagetable, 0, PGROUNDUP(sz) / PGSIZE, 1);
  freewalk(pagetable);
}

// Comparte las paginas fisicas del padre con el hijo
// Marca como COW las paginas con permiso de escritura en ambas tablas
// Retorna cero si tiene exito o menos uno tras deshacer los mapeos del hijo
int
uvmcopy(pagetable_t old, pagetable_t new, uint64 sz)
{
  pte_t *pte;
  uint64 pa, i;
  uint flags;

  for (i = 0; i < sz; i += PGSIZE) {
    if ((pte = walk(old, i, 0)) == 0)
      continue; // La entrada de la tabla todavia no existe
    if ((*pte & PTE_V) == 0)
      continue; // La pagina fisica todavia no esta asignada
    pa = PTE2PA(*pte);
    flags = PTE_FLAGS(*pte);
    if (flags & PTE_W)
      flags = (flags & ~PTE_W) | PTE_COW;
    if (mappages(new, i, PGSIZE, pa, flags) != 0)
      goto err;
    kref_inc((void *)pa);
  }

  // Cambia los permisos del padre cuando todos los mapeos del hijo estan listos
  for (i = 0; i < sz; i += PGSIZE) {
    pte = walk(old, i, 0);
    if (pte && (*pte & (PTE_V | PTE_W)) == (PTE_V | PTE_W))
      *pte = (*pte & ~PTE_W) | PTE_COW;
  }
  return 0;

err:
  uvmunmap(new, 0, i / PGSIZE, 1);
  return -1;
}

// Quita el permiso de acceso de usuario de una entrada
// Exec lo usa para proteger la pagina de guarda de la pila
void
uvmclear(pagetable_t pagetable, uint64 va)
{
  pte_t *pte;

  pte = walk(pagetable, va, 0);
  if (pte == 0)
    panic("uvmclear");
  *pte &= ~PTE_U;
}

// Copia una pagina COW y devuelve la direccion fisica de la copia
// Retorna 0 si el mapeo no admite COW o si no hay memoria
uint64
cowresolve(pagetable_t pagetable, uint64 sz, uint64 va)
{
  uint64 pa;
  pte_t *pte;
  char *mem;
  uint flags;

  if (va >= sz || va >= MAXVA)
    return 0;
  pte = walk(pagetable, PGROUNDDOWN(va), 0);
  if (pte == 0)
    return 0;
  flags = PTE_FLAGS(*pte);
  if ((flags & (PTE_V | PTE_U | PTE_COW | PTE_W)) !=
      (PTE_V | PTE_U | PTE_COW))
    return 0;

  mem = kalloc();
  if (mem == 0)
    return 0;
  pa = PTE2PA(*pte);
  memmove(mem, (void *)pa, PGSIZE);
  *pte = PA2PTE((uint64)mem) | ((flags | PTE_W) & ~PTE_COW);
  kfree((void *)pa);
  return (uint64)mem;
}

// Copia desde el kernel al espacio de usuario
// Copia len bytes desde src a la direccion virtual dstva de la tabla dada
// Devuelve cero si tiene exito o menos uno si falla
int
copyout(pagetable_t pagetable, uint64 psz, uint64 dstva, char *src, uint64 len)
{
  uint64 n, va0, pa0;
  pte_t *pte;

  while (len > 0) {
    va0 = PGROUNDDOWN(dstva);
    if (va0 >= MAXVA)
      return -1;

    pa0 = walkaddr(pagetable, va0);
    if (pa0 == 0) {
      if ((pa0 = vmfault(pagetable, psz, va0, 0)) == 0) {
        return -1;
      }
    }

    pte = walk(pagetable, va0, 0);
    // Separa la pagina COW antes de escribir desde el kernel
    if ((*pte & PTE_W) == 0) {
      pa0 = cowresolve(pagetable, psz, va0);
      if (pa0 == 0)
        return -1;
    }

    n = PGSIZE - (dstva - va0);
    if (n > len)
      n = len;
    memmove((void *)(pa0 + (dstva - va0)), src, n);

    len -= n;
    src += n;
    dstva = va0 + PGSIZE;
  }
  return 0;
}

// Copia desde el espacio de usuario al kernel
// Copia len bytes a dst desde la direccion virtual srcva de la tabla dada
// Devuelve cero si tiene exito o menos uno si falla
int
copyin(pagetable_t pagetable, uint64 psz, char *dst, uint64 srcva, uint64 len)
{
  uint64 n, va0, pa0;

  while (len > 0) {
    va0 = PGROUNDDOWN(srcva);
    pa0 = walkaddr(pagetable, va0);
    if (pa0 == 0) {
      if ((pa0 = vmfault(pagetable, psz, va0, 1)) == 0) {
        return -1;
      }
    }
    n = PGSIZE - (srcva - va0);
    if (n > len)
      n = len;
    memmove(dst, (void *)(pa0 + (srcva - va0)), n);

    len -= n;
    dst += n;
    srcva = va0 + PGSIZE;
  }
  return 0;
}

// Copia una cadena terminada en un byte nulo desde el usuario al kernel
// Copia a dst desde la direccion virtual srcva de la tabla dada
// Se detiene al encontrar el byte nulo o alcanzar el limite max
// Devuelve cero si tiene exito o menos uno si falla
int
copyinstr(pagetable_t pagetable, uint64 psz, char *dst, uint64 srcva,
          uint64 max)
{
  uint64 n, va0, pa0;
  int got_null = 0;

  while (got_null == 0 && max > 0) {
    va0 = PGROUNDDOWN(srcva);
    pa0 = walkaddr(pagetable, va0);
    if (pa0 == 0) {
      if ((pa0 = vmfault(pagetable, psz, va0, 1)) == 0) {
        return -1;
      }
    }
    n = PGSIZE - (srcva - va0);
    if (n > max)
      n = max;

    char *p = (char *)(pa0 + (srcva - va0));
    while (n > 0) {
      if (*p == '\0') {
        *dst = '\0';
        got_null = 1;
        break;
      } else {
        *dst = *p;
      }
      --n;
      --max;
      p++;
      dst++;
    }

    srcva = va0 + PGSIZE;
  }
  if (got_null) {
    return 0;
  } else {
    return -1;
  }
}

// Reserva y mapea memoria cuando el proceso accede a una pagina
// La pagina debe corresponder a una reserva diferida de sys sbrk
// Devuelve cero si va es invalida o si ya esta mapeada
// Tambien devuelve cero si falta memoria y devuelve la direccion fisica si tiene exito
uint64
vmfault(pagetable_t pagetable, uint64 psz, uint64 va, int read)
{
  uint64 mem;

  if (va >= psz)
    return 0;
  va = PGROUNDDOWN(va);
  if (ismapped(pagetable, va)) {
    return 0;
  }
  mem = (uint64)kalloc();
  if (mem == 0)
    return 0;
  memset((void *)mem, 0, PGSIZE);
  if (mappages(pagetable, va, PGSIZE, mem, PTE_W | PTE_U | PTE_R) != 0) {
    kfree((void *)mem);
    return 0;
  }
  return mem;
}

int
ismapped(pagetable_t pagetable, uint64 va)
{
  pte_t *pte = walk(pagetable, va, 0);
  if (pte == 0) {
    return 0;
  }
  if (*pte & PTE_V) {
    return 1;
  }
  return 0;
}
