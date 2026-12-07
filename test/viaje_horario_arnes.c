/* Arnés del test del cambio de horario (ver viaje_horario.sh).
 *
 * El cuerpo de salida_noches() es el REAL de main/salida.c; aqui solo se
 * sustituyen las funciones que dicen si ha cambiado el horario mientras el
 * tramo estaba abierto: desde el 29-oct-2026 (B19) salida_noches() pregunta
 * salida_delta_epoch(), que es la que sabe CON QUE DESFASE se abrio el tramo;
 * aqui se le da el delta fijo de cada caso. Se dejan tambien los stubs de
 * reloj_delta_horario*() para no tener que tocarlos si vuelven a usarse.
 *
 * A4-N2 (auditoria del 07-dic-2026): el delta corrige DURACIONES, no el dia de
 * calendario. salida_noches() tiene que dividir por 86400 el inicio CRUDO; si
 * le suma el salto de horario, la pernocta que empieza a las 23:30 de la noche
 * del cambio de primavera se va al dia siguiente y cuenta 0 noches. */
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>

__DELTA__

__FN__

#define DIA  86400u
#define H(h) ((uint32_t)(h) * 3600u)

static int fallos = 0, pruebas = 0;
static void caso(const char *que, int delta, uint32_t ini, uint32_t fin, uint32_t esperado)
{
    g_delta = delta;
    uint32_t got = salida_noches(ini, fin);
    pruebas++;
    if (got != esperado) {
        printf("FALLO  %-42s delta=%d -> %u noches (esperado %u)\n", que, delta, got, esperado);
        fallos++;
    } else {
        printf("ok     %-42s -> %u\n", que, got);
    }
}

int main(void)
{
    /* Una pernocta normal: de las 22:00 a las 08:00 del dia siguiente = 1 noche. */
    caso("noche normal (22:00 -> 08:00)", 0, H(22), DIA + H(8), 1);
    /* La misma noche, cruzando el cambio a horario de invierno: el epoch_local
     * del inicio quedo en la escala vieja, asi que se le suma -3600. */
    caso("la misma, cruzando a invierno", -3600, H(22), DIA + H(8), 1);
    caso("la misma, cruzando a verano",   +3600, H(22), DIA + H(8), 1);
    /* Y el caso que de verdad cambia el resultado: entra a las 00:30 y sale a
     * las 23:30 del mismo dia -> 0 noches. */
    caso("entra y sale el mismo dia", 0, DIA + H(0) + 1800, DIA + H(23) + 1800, 0);
    /* A4-N2: los dos sentidos del cambio, con inicio a las 23:30 y a las 00:30.
     * El dia de calendario sale del inicio CRUDO (hora de pared del tramo). */
    caso("primavera: 23:30 -> 08:00",       +3600, H(23) + 1800, DIA + H(8), 1);
    caso("primavera: 00:30 -> 23:30",       +3600, DIA + 1800, DIA + H(23) + 1800, 0);
    caso("otono: 23:30 -> 08:00",           -3600, H(23) + 1800, DIA + H(8), 1);
    caso("otono: 00:30 -> 23:30",           -3600, DIA + 1800, DIA + H(23) + 1800, 0);
    /* Fin antes que inicio: 0, nunca un numero absurdo. */
    caso("fin antes que inicio", 0, DIA + H(8), H(22), 0);
    caso("varios dias", 0, H(9), 3 * DIA + H(9), 3);
    printf("\n%d pruebas, %d fallos\n", pruebas, fallos);
    return fallos ? 1 : 0;
}
