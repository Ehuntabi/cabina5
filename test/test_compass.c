/* test_compass.c - La correccion del offset de la brujula, sin placa.
 *
 * Compila main/compass_calculo.c TAL CUAL (es puro C, sin ESP-IDF) y le pasa
 * casos. Lo que se prueba es lo que puede salir mal en la furgo:
 *   - que aprenda con el vehiculo parado o con el GPS sin fix (no debe);
 *   - que la calibracion del BNO055 no este hecha (no debe);
 *   - que hagan falta 3 muestras consecutivas y que un valor raro las reinicie;
 *   - que no se actualice mas de una vez por segundo ni de un salto brusco;
 *   - que el paso por 0/360 (350 y 10 se llevan 20) no enloquezca;
 *   - que olvidarlo (boton "Calibrar brujula") lo deje como recien grabada y
 *     se pueda volver a aprender con otro valor;
 *   - que el sentido del rumbo sea el de una BRUJULA (N=0, E=90) y no el del
 *     BNO055 (antihorario), que es el fallo que traia la aguja espejada.
 *
 * Uso: bash test/test_compass.sh   (o test/run.sh, que lo incluye)
 */
#include <math.h>
#include <stdio.h>

#include "compass_calculo.h"

static int fallos;

static void ok(bool cond, const char *que)
{
    if (!cond) {
        printf("FALLO: %s\n", que);
        fallos++;
    }
}

static void aprox(float a, float b, float eps, const char *que)
{
    if (fabsf(a - b) > eps) {
        printf("FALLO: %s (%.4f != %.4f)\n", que, (double)a, (double)b);
        fallos++;
    }
}

/* Pasa una muestra y devuelve lo que diga compass_calculo_paso(). */
static bool paso(compass_calculo_t *c, float rumbo, float curso, float vel,
                 bool nav_ok, bool cal_ok, int64_t t, bool *cambio)
{
    return compass_calculo_paso(c, rumbo, curso, vel, nav_ok, cal_ok, t, cambio);
}

/* ── 1. Velocidad baja: parado no se aprende ─────────────────────────────── */
static void test_velocidad_baja(void)
{
    printf("  velocidad baja\n");
    compass_calculo_t c;
    compass_calculo_init(&c, 0, false);
    for (int i = 0; i < 5; i++) {
        bool cambio = true;
        ok(!paso(&c, 100.0f, 110.0f, 19.9f, true, true, i * 200, &cambio),
           "con 19,9 km/h no se usa la muestra");
        ok(!cambio, "con velocidad baja no hay cambio");
    }
    ok(!c.valido, "sigue sin offset valido");
    ok(c.candidatos == 0, "no acumula candidatos con el vehiculo parado");
    ok(c.offset_centi == 0, "el offset no se inventa");

    /* Y a 20,0 justos SI: es el umbral, no "mas de 20". */
    compass_calculo_init(&c, 0, false);
    for (int i = 0; i < 3; i++)
        (void)paso(&c, 100.0f, 110.0f, 20.0f, true, true, i * 200, NULL);
    ok(c.valido, "a 20,0 km/h si se aprende");
}

/* ── 2. Sin fix del GPS o sin calibrar: tampoco ──────────────────────────── */
static void test_sin_nav_o_sin_cal(void)
{
    printf("  sin nav / sin calibracion\n");
    compass_calculo_t c;

    compass_calculo_init(&c, 0, false);
    for (int i = 0; i < 5; i++)
        (void)paso(&c, 100.0f, 110.0f, 60.0f, false, true, i * 200, NULL);
    ok(!c.valido, "sin nav_ok no se aprende");
    ok(c.candidatos == 0, "sin nav_ok no acumula");

    compass_calculo_init(&c, 0, false);
    for (int i = 0; i < 5; i++)
        (void)paso(&c, 100.0f, 110.0f, 60.0f, true, false, i * 200, NULL);
    ok(!c.valido, "con cal_ok=false no se aprende");
    ok(c.candidatos == 0, "con cal_ok=false no acumula");

    /* Y con offset ya valido, una racha sin GPS no lo borra. */
    compass_calculo_init(&c, 1000, true);
    for (int i = 0; i < 5; i++)
        (void)paso(&c, 100.0f, 110.0f, 60.0f, false, false, i * 200, NULL);
    ok(c.valido, "el offset aprendido sobrevive a una racha sin GPS");
    ok(c.offset_centi == 1000, "y no se mueve");
}

/* ── 3. Tres muestras consecutivas ──────────────────────────────────────── */
static void test_tres_muestras(void)
{
    printf("  3 muestras iniciales\n");
    compass_calculo_t c;
    compass_calculo_init(&c, 0, false);
    bool cambio = false;

    /* Sin offset valido, aplicar devuelve el rumbo bruto tal cual. */
    aprox(compass_calculo_aplicar(&c, 123.0f), 123.0f, 0.01f,
          "sin offset, aplicar no toca el rumbo");

    ok(paso(&c, 100.0f, 110.0f, 60.0f, true, true, 0, &cambio),
       "la 1a muestra se usa");
    ok(!c.valido && c.candidatos == 1 && !cambio,
       "con una muestra todavia no hay offset");

    ok(paso(&c, 100.0f, 110.0f, 60.0f, true, true, 200, &cambio),
       "la 2a muestra se usa");
    ok(!c.valido && c.candidatos == 2 && !cambio,
       "con dos tampoco");

    ok(paso(&c, 100.0f, 110.0f, 60.0f, true, true, 400, &cambio),
       "la 3a muestra se usa");
    ok(c.valido, "a la tercera hay offset");
    ok(cambio, "a la tercera avisa del cambio");
    aprox((float)c.offset_centi / 100.0f, 10.0f, 0.01f, "offset = 10 grados");
    aprox(compass_calculo_aplicar(&c, 100.0f), 110.0f, 0.01f,
          "aplicar(100) = 110");
}

/* ── 4. Un valor raro reinicia el aprendizaje ───────────────────────────── */
static void test_outlier(void)
{
    printf("  outlier\n");
    compass_calculo_t c;

    /* Dos buenas (diff=10) y una que no cuadra con el candidato (+20): la
     * racha empieza de nuevo en la rara. */
    compass_calculo_init(&c, 0, false);
    (void)paso(&c, 100.0f, 110.0f, 60.0f, true, true, 0, NULL);
    (void)paso(&c, 100.0f, 110.0f, 60.0f, true, true, 200, NULL);
    (void)paso(&c, 100.0f, 130.0f, 60.0f, true, true, 400, NULL);
    ok(!c.valido, "un valor a 20 grados del candidato no vale");
    ok(c.candidatos == 1, "la racha se reinicia en ese valor");
    aprox(c.candidato, 30.0f, 0.01f, "el candidato nuevo es el outlier");

    /* Y con 3 de ese nuevo candidato, se aprende el. */
    (void)paso(&c, 100.0f, 130.0f, 60.0f, true, true, 600, NULL);
    (void)paso(&c, 100.0f, 130.0f, 60.0f, true, true, 800, NULL);
    ok(c.valido, "tres iguales al candidato nuevo si valen");
    aprox((float)c.offset_centi / 100.0f, 30.0f, 0.01f, "offset = 30 grados");

    /* Una diferencia de mas de 45 grados ni empieza: se tira. */
    compass_calculo_init(&c, 0, false);
    (void)paso(&c, 100.0f, 110.0f, 60.0f, true, true, 0, NULL);
    (void)paso(&c, 100.0f, 110.0f, 60.0f, true, true, 200, NULL);
    bool cambio = true;
    ok(!paso(&c, 100.0f, 160.0f, 60.0f, true, true, 400, &cambio),
       "diff >= 45 no se usa");
    ok(!cambio && c.candidatos == 0, "y borra la racha");

    /* Con offset ya valido, un salto de 50 grados se descarta y no lo mueve. */
    compass_calculo_init(&c, 0, true);
    ok(!paso(&c, 100.0f, 150.0f, 60.0f, true, true, 1000, NULL),
       "con offset valido, un error de 50 grados se descarta");
    ok(c.offset_centi == 0, "y el offset no se mueve");
}

/* ── 5. Actualizacion lenta y con tope ──────────────────────────────────── */
static void test_actualizacion_lenta(void)
{
    printf("  actualizacion lenta (1 Hz y tope de 2 grados)\n");
    compass_calculo_t c;

    /* Error de 44 grados: alfa 0,05 pediria 2,2 -> se recorta a 2,0. */
    compass_calculo_init(&c, 0, true);
    bool cambio = false;
    ok(paso(&c, 100.0f, 144.0f, 60.0f, true, true, 1000, &cambio),
       "a los 1000 ms se actualiza");
    ok(cambio, "y avisa del cambio");
    aprox((float)c.offset_centi / 100.0f, 2.0f, 0.01f,
          "el paso se recorta a 2 grados");

    /* 200 ms despues: la puerta de 1 Hz lo impide. */
    cambio = true;
    ok(!paso(&c, 100.0f, 144.0f, 60.0f, true, true, 1200, &cambio),
       "a los 200 ms no se actualiza");
    ok(!cambio, "ni avisa");
    aprox((float)c.offset_centi / 100.0f, 2.0f, 0.01f, "el offset no se mueve");

    /* Al segundo siguiente, otro paso de 2 grados. */
    ok(paso(&c, 100.0f, 144.0f, 60.0f, true, true, 2000, NULL),
       "a los 2000 ms si");
    aprox((float)c.offset_centi / 100.0f, 4.0f, 0.01f,
          "segundo paso: 4 grados");

    /* Con error pequeno se aplica alfa 0,05 normal (10 grados -> 0,5). */
    compass_calculo_init(&c, 0, true);
    ok(paso(&c, 100.0f, 110.0f, 60.0f, true, true, 1000, NULL),
       "error de 10 grados se usa");
    aprox((float)c.offset_centi / 100.0f, 0.5f, 0.01f,
          "0,05 * 10 = 0,5 grados");
}

/* ── 6. El paso por 0/360 ───────────────────────────────────────────────── */
static void test_wrap(void)
{
    printf("  wrap 350/-10\n");
    compass_calculo_t c;

    /* Aprendizaje cruzando el norte: 350 y 10 se llevan 20, no 340. */
    compass_calculo_init(&c, 0, false);
    for (int i = 0; i < 3; i++)
        (void)paso(&c, 350.0f, 10.0f, 60.0f, true, true, i * 200, NULL);
    ok(c.valido, "se aprende cruzando el norte");
    aprox((float)c.offset_centi / 100.0f, 20.0f, 0.01f, "offset = +20");
    aprox(compass_calculo_aplicar(&c, 350.0f), 10.0f, 0.01f,
          "350 corregido es 10");
    aprox(compass_calculo_aplicar(&c, 355.0f), 15.0f, 0.01f,
          "355 corregido es 15");
    aprox(compass_calculo_aplicar(&c, 10.0f), 30.0f, 0.01f,
          "10 corregido es 30");

    /* Correccion fina tambien cruzando el norte: curso 0, bruto 350 -> diff
     * 10, error -10 respecto al offset 20 -> -0,5 grados. */
    ok(paso(&c, 350.0f, 0.0f, 60.0f, true, true, 1400, NULL),
       "la correccion fina cruza el norte");
    aprox((float)c.offset_centi / 100.0f, 19.5f, 0.01f, "offset = 19,5");
    aprox(compass_calculo_aplicar(&c, 350.0f), 9.5f, 0.01f,
          "350 corregido es 9,5");

    /* Offset negativo: aplicar envuelve a [0, 360). */
    compass_calculo_init(&c, -3500, true);
    aprox(compass_calculo_aplicar(&c, 10.0f), 335.0f, 0.01f,
          "offset -35 sobre 10 da 335");
}

/* ── 7. Olvidar el offset (boton "Calibrar brujula") ────────────────────── */
static void test_olvidar(void)
{
    printf("  olvidar el offset\n");
    compass_calculo_t c;
    compass_calculo_init(&c, -1250, true);
    aprox(compass_calculo_aplicar(&c, 100.0f), 87.5f, 0.01f,
          "con offset -12,5 se aplica");

    compass_calculo_olvidar(&c);
    ok(!c.valido, "tras olvidar no hay offset valido");
    ok(c.offset_centi == 0, "tras olvidar el offset es cero");
    ok(c.candidatos == 0, "tras olvidar no quedan candidatos");
    ok(c.ultimo_ms == 0, "tras olvidar no queda la marca de tiempo");
    aprox(compass_calculo_aplicar(&c, 100.0f), 100.0f, 0.01f,
          "tras olvidar, aplicar devuelve el bruto");

    /* Y se vuelve a aprender de cero, con otro valor: no se queda el viejo. */
    for (int i = 0; i < 3; i++)
        (void)paso(&c, 100.0f, 130.0f, 60.0f, true, true, i * 200, NULL);
    ok(c.valido, "se vuelve a aprender tras olvidar");
    aprox((float)c.offset_centi / 100.0f, 30.0f, 0.01f, "nuevo offset = +30");
    aprox(compass_calculo_aplicar(&c, 100.0f), 130.0f, 0.01f,
          "aplicar(100) = 130");

    /* Olvidar sin haber aprendido nada, y con puntero nulo: no revienta. */
    compass_calculo_olvidar(&c);
    compass_calculo_olvidar(&c);
    ok(!c.valido && c.offset_centi == 0, "olvidar dos veces tampoco");
    compass_calculo_olvidar(NULL);
}

/* ── 8. El sentido del rumbo (13-dic-2026) ──────────────────────────────
 *
 * El BNO055 da su rumbo en sentido ANTIHORARIO (regla de la mano derecha
 * sobre su Z, que va hacia el cielo) y una brujula cuenta HORARIO. Esto
 * compila la conversion que usa tilt_get_heading, y es lo que fija el
 * convenio: si alguien la "arregla" poniendo 360-bruto, el 0 saldria 360.
 *
 * El caso que delata el espejo en la furgo: el morro al ESTE tiene que dar
 * 90, y al OESTE 270. Con el signo viejo salia al reves (Oeste 90, Este 270):
 * acertaba al norte y al sur y mentia en los otros dos. */
static void test_sentido_brujula(void)
{
    printf("  sentido de la brujula (BNO055 antihorario -> brujula horario)\n");

    aprox(compass_rumbo_desde_bruto(0.0f),    0.0f,   0.01f, "bruto 0 (norte) -> 0");
    aprox(compass_rumbo_desde_bruto(90.0f),   270.0f, 0.01f,
          "bruto 90 (morro al OESTE) -> 270");
    aprox(compass_rumbo_desde_bruto(180.0f),  180.0f, 0.01f, "bruto 180 (sur) -> 180");
    aprox(compass_rumbo_desde_bruto(270.0f),  90.0f,  0.01f,
          "bruto 270 (morro al ESTE) -> 90");
    aprox(compass_rumbo_desde_bruto(359.5f),  0.5f,   0.01f,
          "359,5 -> 0,5 (no 360)");
    aprox(compass_rumbo_desde_bruto(-10.0f),  10.0f,  0.01f,
          "un bruto negativo tambien se envuelve");
    aprox(compass_rumbo_desde_bruto(720.0f),  0.0f,   0.01f,
          "una vuelta de mas no cambia nada");

    /* Girando a la DERECHA (rumbo de brujula que SUBE) el bruto del BNO055
     * BAJA: pasar de bruto 0 a bruto 350 son 10 grados a la derecha, y tiene
     * que salir 10, no 350. Es justo lo que hacia el signo viejo. */
    ok(compass_rumbo_desde_bruto(350.0f) > compass_rumbo_desde_bruto(0.0f),
       "al girar a la derecha la brujula sube (el bruto baja)");
    aprox(compass_rumbo_desde_bruto(350.0f), 10.0f, 0.01f,
          "bruto 350 (10 grados a la derecha del norte) -> brujula 10");

    /* Y con el offset encima: bruto 90 (brujula 270) con un montaje de +5
     * grados tiene que dar 275, no 265. */
    compass_calculo_t c;
    compass_calculo_init(&c, 500, true);
    aprox(compass_calculo_aplicar(&c, compass_rumbo_desde_bruto(90.0f)),
          275.0f, 0.01f, "bruto 90 + montaje 5 -> 275");
}

int main(void)
{
    printf("test_compass: offset de brujula con rumbo GPS\n");
    test_velocidad_baja();
    test_sin_nav_o_sin_cal();
    test_tres_muestras();
    test_outlier();
    test_actualizacion_lenta();
    test_wrap();
    test_olvidar();
    test_sentido_brujula();

    if (fallos) {
        printf("test_compass: %d FALLOS\n", fallos);
        return 1;
    }
    printf("test_compass: OK\n");
    return 0;
}
