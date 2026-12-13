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

/* ── EL SENTIDO DEL RUMBO (13-dic-2026) ──────────────────────────────────
 *
 * El registro de Euler del BNO055 NO da un rumbo de brujula: da el angulo de
 * giro segun la REGLA DE LA MANO DERECHA sobre la vertical (Bosch lo dice en
 * su foro: rotaciones intrinsecas y "you can simply use the right-hand rule to
 * decide the increase direction"). Con el chip boca arriba (su Z hacia el
 * cielo, que es como va montado aqui: en reposo devuelve +9,8 m/s2 en Z) eso
 * quiere decir que el rumbo del BNO055 CRECE EN SENTIDO ANTIHORARIO visto
 * desde arriba: girando a la izquierda.
 *
 * Una brujula cuenta al reves: N=0, E=90, S=180, O=270, o sea HORARIO. Por eso
 * un rumbo bruto de 90 (el morro 90 grados a la izquierda del norte, o sea
 * mirando al OESTE) es un rumbo de brujula de 270.
 *
 * Todo lo de arriba (aprendizaje con el GPS, offset, aguja y letra) habla ya
 * en sentido de brujula: la conversion se hace UNA vez, al salir del driver
 * (tilt_get_heading), con esta funcion. Si algun dia se cambia de sensor o de
 * montaje hay que volver a comprobarlo en la placa: el sintoma de equivocarse
 * es una aguja ESPEJADA, que acierta al norte y al sur y miente al este y al
 * oeste; y el offset del GPS no la puede arreglar, porque la diferencia con el
 * COG cambia con el rumbo (y con el tope de 45 grados ni se aprende). */
float compass_rumbo_desde_bruto(float bruto);

#ifdef __cplusplus
}
#endif
