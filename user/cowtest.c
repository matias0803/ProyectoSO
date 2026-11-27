#include "kernel/types.h"
#include "user/user.h"

// pro tip: xv6 puede utilizar hasta 128 MB de memoria por defecto

int main(int argc, char *argv[]) {

    // test 1: procesos que exceden el máximo de RAM
    printf("Test 1 start\n");

    int assign = 80 * 1024 * 1024;

    // asignar 80 MB de memoria para el proceso
    char* mem = sbrk(assign);

    if (mem == (char*)-1) {
        // error en asignación
        printf("Error: sbrk() retorna -1\n");
        exit(1);
    }

    // inicializar memoria asignada
    for (int i = 0; i < assign; i++) {
        mem[i] = 1;
    }

    // crear variable compartida
    int x = 10;

    printf("Valor original: %d\n", x);

    // duplicar proceso
    int pid = fork();

    if (pid < 0) {
        // error al forkear
        printf("Error: fork() retorna -1\n");
        exit(1);
    } else if (pid == 0) {
        // proceso hijo
        x += 15;
        printf("Valor asignado por el hijo: %d\n", x);
        exit(0);
    } else {
        // proceso padre
        wait(0); // esperar a que hijo modifique la variable
        printf("Valor en el padre: %d\n", x); // debería ser 10
    }

    printf("Test 1 success\n");

    // liberar espacio asignado
    sbrk(-assign);



    // test 2: varios procesos escribiendo a memoria
    printf("Test 2 start\n");

    assign = 45 * 1024 * 1024; // 45 MB

    // asignar e inicializar
    mem = sbrk(assign);

    if (mem == (char*)-1) {
        // error en asignación
        printf("Error: sbrk() retorna -1\n");
        exit(1);
    }

    for (int i = 0; i < assign; i++) {
        mem[i] = 1;
    }

    // crear 3 hijos que escriban a todas las páginas
    // 3 hijos de 45 MB cada uno suman 135 MB
    printf("Iniciando 3 procesos hijo\n");
    for (int i = 0; i < 3; i++) {
        int pid = fork();
        if (pid < 0) {
            printf("Error: fork() retorna -1\n");
            exit(1);
        }

        if (pid == 0) {
            // proceso hijo

            // escribir valores distintos en cada página
            // hijo va a ser detenido por el SO debido a falta de memoria
            for (int i = 0; i < assign; i += 4096) { // i funciona como offset
                mem[i] = i + 2; // número distinto de 1
            }

            printf("Proceso hijo %d finalizado\n", i + 1);
            exit(0);
        }
    }

    // proceso padre
    // esperar a la finalización de los hijos
    for (int i = 0; i < 3; i++) {
        wait(0);
    }

    // validar que las páginas del padre no hayan sido alteradas
    printf("Revisando memoria de padre\n");
    for (int i = 0; i < assign; i += 4096) {
        if (mem[i] != 1) {
            printf("Error: memoria sobreescrita en %d\n", i);
            exit(1);
        }
    }
    printf("Memoria padre OK\n");

    printf("Test 2 success\n");

    sbrk(-assign);

    printf("ALL COW TESTS PASSED\n");

    exit(0);
}