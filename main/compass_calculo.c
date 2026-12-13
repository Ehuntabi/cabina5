/* compass_calculo.c - La cuenta del offset de la brujula, sin ESP-IDF.
 *
 * Ver la cabecera (compass_calculo.h) para el porque y para los numeros.
 * Aqui solo hay matematica: se compila tal cual en el PC para los tests.
 */
#include "compass_calculo.h"
#include <math.h>

/* Diferencia de angulos al rango [-180, 180). Se usa para comparar rumbos:
 * 350 y 10 se llevan 20 grados, no 340. El 180 exacto cae al lado negativo,
 * que es lo mismo que decir que el rango es cerrado por la izquierda. */
static float wrap180(float d)
{
    d = fmodf(d + 180.0f, 360.0f);
    if (d < 0.0f) d += 360.0f;
    return d - 180.0f;
}

/* Un angulo cualquiera al rango [0, 360). Es lo que se pinta. */
static float wrap360(float d)
{
    d = fmodf(d, 360.0f);
    if (d < 0.0f) d += 360.0f;
    return d;
}

void compass_calculo_init(compass_calculo_t *c, int16_t offset_inicial,
                          bool valido_inicial)
{
    if (!c) return;
    c->valido       = valido_inicial;
    c->offset_centi = offset_inicial;
    c->candidatos   = 0;
    c->candidato    = 0.0f;
    c->ultimo_ms    = 0;
}

void compass_calculo_olvidar(compass_calculo_t *c)
{
    if (!c) return;
    /* Se deja como recien grabada: sin offset, a cero y sin candidatos a
     * medias. 'ultimo_ms' tambien a cero, para que la primera correccion fina
     * no se frene por el intervalo del offset olvidado. */
    c->valido       = false;
    c->offset_centi = 0;
    c->candidatos   = 0;
    c->candidato    = 0.0f;
    c->ultimo_ms    = 0;
}

bool compass_calculo_paso(compass_calculo_t *c, float rumbo_bruto, float curso,
                          float vel_kmh, bool nav_ok, bool cal_ok,
                          int64_t ahora_ms, bool *cambio)
{
    if (!c) return false;
    if (cambio) *cambio = false;

    /* SIN LAS TRES CONDICIONES NO SE APRENDE NI SE CORRIGE. La velocidad es la
     * del GPS: parado, el COG es ruido (o el ultimo de cuando ibas andando) y
     * corregir con el seria peor que no hacer nada. */
    if (!nav_ok || !cal_ok || !(vel_kmh >= COMPASS_VEL_MIN_KMH)) {
        /* Las muestras del aprendizaje inicial tienen que ser CONSECUTIVAS: si
         * el vehiculo se para (o el GPS pierde el fix) a mitad, se empieza de
         * cero. Con offset ya valido no se toca nada: se conserva. */
        if (!c->valido) c->candidatos = 0;
        return false;
    }

    const float diff = wrap180(curso - rumbo_bruto);

    if (!c->valido) {
        /* ── APRENDIZAJE INICIAL ──────────────────────────────────────────
         * Tres muestras seguidas que se lleven poco entre si. La primera fija
         * el candidato; las dos siguientes tienen que quedar a menos de 10
         * grados de el (comparando con wrap, por si el corte de 180 cae en
         * medio). A la tercera, el candidato pasa a ser el offset. */
        if (fabsf(diff) >= COMPASS_DIF_MAX_DEG) {
            c->candidatos = 0;
            return false;
        }
        if (c->candidatos == 0) {
            c->candidato  = diff;
            c->candidatos = 1;
            return true;
        }
        const float d = wrap180(diff - c->candidato);
        if (fabsf(d) >= COMPASS_CANDIDATO_TOL_DEG) {
            /* No cuadra con el candidato: este empieza uno nuevo. */
            c->candidato  = diff;
            c->candidatos = 1;
            return true;
        }
        c->candidatos++;
        if (c->candidatos >= COMPASS_MUESTRAS_INICIALES) {
            c->offset_centi = (int16_t)lroundf(c->candidato * 100.0f);
            c->valido       = true;
            c->candidatos   = 0;
            /* La primera correccion fina se deja para dentro de un segundo:
             * este offset ya es bueno y no hace falta moverlo en el mismo
             * suspiro. */
            c->ultimo_ms = ahora_ms;
            if (cambio) *cambio = true;
        }
        return true;
    }

    /* ── CORRECCION FINA (ya hay offset) ────────────────────────────────
     * Si la diferencia con el offset guardado es de mas de 45 grados, la
     * muestra no es de fiar (giro brusco, GPS loco, brujula descalibrada de
     * golpe): se descarta y se espera a la siguiente. */
    const float offset_deg = (float)c->offset_centi / 100.0f;
    const float error = wrap180(diff - offset_deg);
    if (fabsf(error) >= COMPASS_DIF_MAX_DEG) return false;

    /* Una vez por segundo como mucho. Con la pantalla de inclinacion delante
     * esto se llama cada 200 ms, asi que sin esta puerta el filtro iria cinco
     * veces mas deprisa de lo decidido. */
    if (c->ultimo_ms != 0 && (ahora_ms - c->ultimo_ms) < COMPASS_INTERVALO_MS)
        return false;

    float paso = error * COMPASS_ALFA;
    if (paso >  COMPASS_PASO_MAX_DEG) paso =  COMPASS_PASO_MAX_DEG;
    if (paso < -COMPASS_PASO_MAX_DEG) paso = -COMPASS_PASO_MAX_DEG;

    const int16_t nuevo = (int16_t)lroundf(wrap180(offset_deg + paso) * 100.0f);
    c->ultimo_ms = ahora_ms;
    if (nuevo != c->offset_centi) {
        c->offset_centi = nuevo;
        if (cambio) *cambio = true;
    }
    return true;
}

float compass_calculo_aplicar(const compass_calculo_t *c, float rumbo_bruto)
{
    if (!c || !c->valido) return rumbo_bruto;
    return wrap360(rumbo_bruto + (float)c->offset_centi / 100.0f);
}

float compass_rumbo_desde_bruto(float bruto)
{
    /* Negar y envolver, no "360 - bruto": asi tambien vale con valores fuera
     * de [0,360) (el 0 se queda en 0 y no en 360) y con negativos. */
    return wrap360(-bruto);
}
