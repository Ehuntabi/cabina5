/* compass_calculo.h - Correccion del offset de la brujula con el rumbo GPS.
 *
 * POR QUE EXISTE (07-dic-2026). El BNO055 va montado en la pantalla y su
 * "norte" no tiene por que coincidir con el del vehiculo: entre el soporte y
 * el propio chip hay un error fijo de instalacion. La calibracion interna del
 * BNO055 (los offsets/radios del magnetometro) corrige el HIERRO y las
 * corrientes, no el giro del montaje, y ademas se pierde al apagar. Lo que
 * falta es un offset de RUMBO: cuando el vehiculo circula, la P4 manda por el
 * puerto 4244 el rumbo verdadero del GPS (COG); la diferencia con el rumbo
 * bruto del BNO055 es ese error, y se aprende poco a poco.
 *
 * ESTE FICHERO ES SOLO LA CUENTA: no incluye ESP-IDF, no toca NVS, no lee
 * sensores. Asi se prueba entero en el PC (test/test_compass.c). El envoltorio
 * que habla con la NVS y con el modelo de datos es main/compass.c.
 *
 * El offset se guarda en CENTESIMAS de grado, igual que la calibracion del
 * nivel (tilt.c): un int16 llega de sobra para [-180, 180] grados y no hay
 * que inventar un formato.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Los numeros de la correccion ────────────────────────────────────────
 *
 * 20 km/h: por debajo, el COG del GPS no es de fiar (a paso de peatones el
 * rumbo baila muchos grados) y el vehiculo puede estar girando. Se exige
 * circular de verdad para aprender.
 *
 * 45 grados: si la diferencia entre GPS y brujula pasa de esto, o el sensor
 * esta muy mal montado o el GPS va con otro rumbo (reculo, deriva). No se
 * aprende de una muestra asi ni se corrige con ella.
 *
 * 0.05: cuantas veces se aplica el error en cada paso (filtro lento). Una
 * correccion brusca se veria en la aguja como un salto; con esto converge en
 * decenas de segundos y no se nota.
 *
 * 3 muestras: al arrancar de cero no se fia de una sola medida. Hacen falta
 * tres consecutivas que ademas coincidan entre si (10 grados) para fijar el
 * offset inicial.
 *
 * 2 grados por segundo: tope duro del paso. Con alfa 0.05 y un error de 45
 * grados saldria 2,25; se recorta para que la aguja nunca gire mas deprisa de
 * lo que puede girar el vehiculo. Como mucho se actualiza una vez por segundo,
 * asi que el tope por actualizacion es 2 grados. */
#define COMPASS_VEL_MIN_KMH        20.0f
#define COMPASS_DIF_MAX_DEG        45.0f
#define COMPASS_ALFA               0.05f
#define COMPASS_MUESTRAS_INICIALES 3
#define COMPASS_CANDIDATO_TOL_DEG  10.0f
#define COMPASS_PASO_MAX_DEG       2.0f
#define COMPASS_INTERVALO_MS       1000

typedef struct {
    bool    valido;        /* hay offset aprendido y se puede aplicar */
    int16_t offset_centi;  /* correccion que se SUMA al rumbo bruto */
    int     candidatos;    /* muestras consecutivas del aprendizaje inicial */
    float   candidato;     /* offset que se esta comprobando, en grados */
    int64_t ultimo_ms;     /* ultima actualizacion valida (0 = ninguna) */
} compass_calculo_t;

/* Deja el estado listo. 'offset_inicial'/'valido_inicial' vienen de la NVS: si
 * no habia nada guardado, valido=false y se aprendera en marcha. */
void compass_calculo_init(compass_calculo_t *c, int16_t offset_inicial,
                          bool valido_inicial);

/* Una muestra. 'rumbo_bruto' es el del BNO055 y 'curso' el COG del GPS, los
 * dos en grados; 'vel_kmh' la velocidad del GPS. Devuelve true si la muestra
 * se ha USADO (para acumular el candidato o para corregir el offset), false
 * si se ha descartado. 'cambio' se pone a true solo cuando el offset
 * almacenado cambia de verdad (no en cada paso que se queda igual). */
bool compass_calculo_paso(compass_calculo_t *c, float rumbo_bruto, float curso,
                          float vel_kmh, bool nav_ok, bool cal_ok,
                          int64_t ahora_ms, bool *cambio);

/* Olvida el offset aprendido: vuelve a "sin offset valido" y a cero, como
 * recien grabada. Lo usa el boton "Calibrar brujula", porque al borrar la
 * calibracion del BNO055 el rumbo bruto puede cambiar y un offset aprendido
 * con el perfil viejo ya no valdria. Despues se vuelve a aprender circulando,
 * igual que la primera vez. */
void compass_calculo_olvidar(compass_calculo_t *c);

/* Rumbo corregido: wrap360(rumbo + offset) si hay offset valido; si no, el
 * rumbo tal cual. */
float compass_calculo_aplicar(const compass_calculo_t *c, float rumbo_bruto);

#ifdef __cplusplus
}
#endif
