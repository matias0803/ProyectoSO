#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"

struct spinlock tickslock;
uint ticks;

extern char trampoline[], uservec[];

// La rutina ensambladora kernelvec llama a kerneltrap
void kernelvec();

extern int devintr();

void
trapinit(void)
{
  initlock(&tickslock, "time");
}

// Configura el manejo de excepciones e interrupciones en el kernel
void
trapinithart(void)
{
  w_stvec((uint64)kernelvec);
}

//
// Atiende interrupciones excepciones y llamadas al sistema desde el usuario
// El trampolin llama a esta funcion y retoma el control al finalizar
// Devuelve el valor de satp de usuario para que el trampolin cambie de tabla
//
uint64
usertrap(void)
{
  int which_dev = 0;

  if ((r_sstatus() & SSTATUS_SPP) != 0)
    panic("usertrap: not from user mode");

  // Envia las interrupciones y excepciones a kerneltrap
  // El procesador ya esta ejecutando en el kernel
  w_stvec((uint64)kernelvec); // Vector de interrupciones y excepciones del kernel

  struct proc *p = myproc();

  // Guarda el contador de programa del usuario
  p->trapframe->epc = r_sepc();

  if (r_scause() == 8) {
    // Atiende una llamada al sistema

    if (killed(p))
      kexit(-1);

    // El registro sepc apunta a la instruccion ecall
    // El retorno debe continuar en la instruccion siguiente
    p->trapframe->epc += 4;

    // Una interrupcion puede cambiar sepc scause y sstatus
    // Habilita las interrupciones despues de usar esos registros
    intr_on();

    syscall();
  } else if ((which_dev = devintr()) != 0) {
    // La interrupcion del dispositivo ya fue atendida
  } else if (r_scause() == 15 &&
             cowresolve(p->pagetable, p->sz, r_stval()) != 0) {
    // Reintenta la escritura al volver a modo usuario
  } else if ((r_scause() == 15 || r_scause() == 13) &&
             vmfault(p->pagetable, p->sz, r_stval(),
                     (r_scause() == 13) ? 1 : 0) != 0) {
    // Atiende un fallo de pagina por asignacion diferida
  } else {
    printk("usertrap(): unexpected scause 0x%lx pid=%d\n", r_scause(), p->pid);
    printk("            sepc=0x%lx stval=0x%lx\n", r_sepc(), r_stval());
    setkilled(p);
  }

  if (killed(p))
    kexit(-1);

  // Cede la CPU si la interrupcion proviene del temporizador
  if (which_dev == 2)
    yield();

  prepare_return();

  // Prepara la tabla de paginas del usuario que cargara el trampolin
  uint64 satp = MAKE_SATP(p->pagetable);

  // Devuelve el control al trampolin con el valor de satp en a0
  return satp;
}

//
// Prepara el marco de excepcion y los registros para volver a modo usuario
//
void
prepare_return(void)
{
  struct proc *p = myproc();

  // Deshabilita las interrupciones antes de cambiar el destino de las excepciones
  // El destino cambia de kerneltrap a usertrap
  // Asi se evita que una excepcion del kernel termine en usertrap
  intr_off();

  // Dirige las llamadas al sistema interrupciones y excepciones al vector de usuario
  uint64 trampoline_uservec = TRAMPOLINE + (uservec - trampoline);
  w_stvec(trampoline_uservec);

  // Prepara los campos del marco de excepcion que necesita uservec
  // Se usaran la proxima vez que el proceso entre al kernel
  p->trapframe->kernel_satp = r_satp();         // Tabla de paginas del kernel
  p->trapframe->kernel_sp = p->kstack + PGSIZE; // Pila del proceso en el kernel
  p->trapframe->kernel_trap = (uint64)usertrap;
  p->trapframe->kernel_hartid = r_tp(); // Identificador del nucleo que usa cpuid

  // Prepara los registros que usara la instruccion sret del trampolin
  // Esa instruccion regresa al espacio de usuario

  // Configura el nivel de privilegio previo como modo usuario
  unsigned long x = r_sstatus();
  x &= ~SSTATUS_SPP; // Limpia el bit SPP para volver a modo usuario
  x |= SSTATUS_SPIE; // Habilita las interrupciones al volver a modo usuario
  w_sstatus(x);

  // Restaura en sepc el contador de programa guardado del usuario
  w_sepc(p->trapframe->epc);
}

// Recibe interrupciones y excepciones del kernel a traves de kernelvec
// Usa la pila del kernel que este activa
void
kerneltrap()
{
  int which_dev = 0;
  uint64 sepc = r_sepc();
  uint64 sstatus = r_sstatus();
  uint64 scause = r_scause();

  if ((sstatus & SSTATUS_SPP) == 0)
    panic("kerneltrap: not from supervisor mode");
  if (intr_get() != 0)
    panic("kerneltrap: interrupts enabled");

  if ((which_dev = devintr()) == 0) {
    // Interrupcion o excepcion de origen desconocido
    printk("scause=0x%lx sepc=0x%lx stval=0x%lx\n", scause, r_sepc(),
           r_stval());
    panic("kerneltrap");
  }

  // Cede la CPU si la interrupcion proviene del temporizador
  if (which_dev == 2 && myproc() != 0)
    yield();

  // Al ceder la CPU pueden ocurrir otras excepciones
  // Restaura los registros de excepcion para que kernelvec pueda regresar
  w_sepc(sepc);
  w_sstatus(sstatus);
}

void
clockintr()
{
  if (cpuid() == 0) {
    acquire(&tickslock);
    ticks++;
    wakeup(&ticks);
    release(&tickslock);
  }

  // Programa la siguiente interrupcion del temporizador
  // Esto tambien limpia la solicitud de interrupcion actual
  // Un millon de ciclos equivale aproximadamente a una decima de segundo
  w_stimecmp(r_time() + 1000000);
}

// Detecta interrupciones externas o de software
// Atiende la interrupcion detectada
// Devuelve 2 si la interrupcion proviene del temporizador
// Devuelve 1 si proviene de otro dispositivo
// Devuelve 0 si no reconoce el origen
int
devintr()
{
  uint64 scause = r_scause();

  if (scause == 0x8000000000000009L) {
    // Interrupcion externa del supervisor gestionada por el PLIC

    // El valor de irq identifica el dispositivo que interrumpio
    int irq = plic_claim();

    if (irq == UART0_IRQ) {
      uartintr();
    } else if (irq == VIRTIO0_IRQ) {
      virtio_disk_intr();
    } else if (irq) {
      printk("unexpected interrupt irq=%d\n", irq);
    }

    // El PLIC permite una interrupcion pendiente a la vez por dispositivo
    // Se informa al PLIC que la interrupcion ya fue atendida
    // El dispositivo queda habilitado para volver a interrumpir
    if (irq)
      plic_complete(irq);

    return 1;
  } else if (scause == 0x8000000000000005L) {
    // Interrupcion del temporizador
    clockintr();
    return 2;
  } else {
    return 0;
  }
}
