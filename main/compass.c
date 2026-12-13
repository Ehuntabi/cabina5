/* compass.c - Offset de la brujula con el rumbo GPS (ver compass.h).
 *
 * La cuenta (aprendizaje de 3 muestras, filtro lento y topes) esta en
 * compass_calculo.c, que no depende de ESP-IDF y se prueba en el PC. Aqui
 * solo se guarda en la NVS, se lee el modelo de datos y se decide cuando
 * escribir (que en esta placa es flash: no se puede hacer en cada paso).
 */
#include "compass.h"
#include "compass_calculo.h"
#include "data_model.h"
#include "tilt.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"

static const char *TAG = "compass";

/* Namespace y clave propios. NO se usa el de tilt ("tilt") a proposito: aquel
 * guarda la calibracion del nivel y del BNO055, y este offset es otra cosa que
 * se puede borrar sin tocar la calibracion del chip. */
#define COMPASS_NVS_NS        "brujula"
#define COMPASS_NVS_KEY       "offset"

/* VERSION DEL CONVENIO DE RUMBO (13-dic-2026). El offset es relativo al rumbo
 * bruto: si cambia el sentido en que se lee el sensor, el offset guardado ya no
 * vale. Paso una vez, al corregir el signo del BNO055 (antes se leia su rumbo
 * antihorario como si fuera de brujula, o sea espejado). Con la clave de
 * version se detecta un offset del convenio viejo y se TIRA sin tocar nada mas:
 * un offset espejado, aplicado al rumbo nuevo, desviaria la aguja el doble de
 * lo que la desviaba antes. Si algun dia se vuelve a cambiar la lectura, se
 * sube COMPASS_CONV y la conversion se repite sola. */
#define COMPASS_NVS_KEY_VER   "ver"
#define COMPASS_CONV          1

/* Cuando se guarda: si el offset se ha movido mas de 1 grado (para no perder
 * lo aprendido si se corta el contacto) o, como mucho, cada 60 s (para que una
 * deriva lenta tambien quede apuntada). */
#define COMPASS_GUARDAR_DIF_CENTI  100
#define COMPASS_GUARDAR_CADA_MS    60000

static compass_calculo_t s_cal;
/* Lo que hay AHORA en la NVS, para no reescribirla por centesimas y para el
 * log. 's_hay_guardado' distingue "hay un offset guardado" de "el cero es lo
 * que hay", que no es lo mismo la primera vez. */
static int16_t s_guardado_centi;
static bool    s_hay_guardado;
static int64_t s_guardado_ms;
static uint32_t s_fallos_guardado;

static bool nvs_guardar(int16_t offset_centi)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open(COMPASS_NVS_NS, NVS_READWRITE, &h);
    if (e == ESP_OK) {
        e = nvs_set_i16(h, COMPASS_NVS_KEY, offset_centi);
        if (e == ESP_OK) e = nvs_commit(h);
        nvs_close(h);
    }
    if (e != ESP_OK) {
        /* Contado: si la NVS esta fallando, no puede llenar el log cada paso. */
        if ((++s_fallos_guardado % 10) == 1) {
            ESP_LOGW(TAG, "no he podido guardar el offset en NVS (%s, %lu fallos)",
                     esp_err_to_name(e), (unsigned long)s_fallos_guardado);
        }
        return false;
    }
    return true;
}

void compass_init(void)
{
    int16_t offset = 0;
    bool hay = false;

    nvs_handle_t h;
    esp_err_t e = nvs_open(COMPASS_NVS_NS, NVS_READWRITE, &h);
    if (e == ESP_OK) {
        /* ¿De que convenio de rumbo es el offset guardado? (ver COMPASS_CONV).
         * Sin clave de version (instalacion nueva o de antes del 13-dic-2026) se
         * considera viejo: el offset se borra, porque el rumbo de antes iba
         * espejado y su offset no sirve para el de ahora. */
        uint8_t ver = 0;
        esp_err_t ev = nvs_get_u8(h, COMPASS_NVS_KEY_VER, &ver);
        if (ev == ESP_ERR_NVS_NOT_FOUND || (ev == ESP_OK && ver != COMPASS_CONV)) {
            esp_err_t eb = nvs_erase_key(h, COMPASS_NVS_KEY);
            if (eb == ESP_ERR_NVS_NOT_FOUND) eb = ESP_OK;   /* no habia offset */
            esp_err_t ew = ESP_OK;
            if (eb == ESP_OK) {
                ew = nvs_set_u8(h, COMPASS_NVS_KEY_VER, COMPASS_CONV);
                if (ew == ESP_OK) ew = nvs_commit(h);
            }
            if (eb == ESP_OK && ew == ESP_OK) {
                ESP_LOGW(TAG, "convenio de rumbo %d: el offset guardado era del "
                              "convenio viejo (aguja espejada) y se tira; se "
                              "aprendera otra vez circulando", COMPASS_CONV);
            } else {
                /* El offset se ignora igual: mejor sin corregir que corregido
                 * al reves. La version se reintenta en el proximo arranque. */
                ESP_LOGW(TAG, "no he podido pasar el convenio de rumbo en NVS "
                              "(%s/%s): el offset viejo se ignora igual",
                         esp_err_to_name(eb), esp_err_to_name(ew));
            }
        } else if (ev != ESP_OK) {
            ESP_LOGW(TAG, "no he podido leer el convenio de rumbo (%s)",
                     esp_err_to_name(ev));
        }

        /* Solo se carga el offset si el convenio es el de ahora. */
        if (ev == ESP_OK && ver == COMPASS_CONV) {
            e = nvs_get_i16(h, COMPASS_NVS_KEY, &offset);
            if (e == ESP_OK) {
                hay = true;
            } else if (e != ESP_ERR_NVS_NOT_FOUND) {
                ESP_LOGW(TAG, "no he podido leer el offset guardado (%s): se aprendera",
                         esp_err_to_name(e));
            }
        }
        nvs_close(h);
    } else {
        ESP_LOGW(TAG, "no he podido abrir la NVS '%s' (%s): se aprendera",
                 COMPASS_NVS_NS, esp_err_to_name(e));
    }

    compass_calculo_init(&s_cal, offset, hay);
    s_guardado_centi = offset;
    s_hay_guardado   = hay;
    s_guardado_ms    = esp_timer_get_time() / 1000;

    if (hay) {
        ESP_LOGI(TAG, "offset de brujula cargado de NVS: %+.2f grados",
                 (float)offset / 100.0f);
    } else {
        ESP_LOGI(TAG, "sin offset de brujula guardado: se aprendera con el rumbo GPS");
    }
}

void compass_procesar(float rumbo_bruto, uint8_t cal)
{
    mini_data_t d;
    data_model_get(&d);

    /* Sin fix/rumbo del GPS no hay con que comparar. Y sin el perfil de
     * calibracion del BNO055 el rumbo bruto no es absoluto: aprender de el
     * seria apuntar un error que no es el del montaje. */
    if (!d.nav_has) return;
    if (!tilt_tiene_perfil()) return;

    const int64_t ahora = esp_timer_get_time() / 1000;
    const bool antes = s_cal.valido;
    bool cambio = false;
    (void)compass_calculo_paso(&s_cal, rumbo_bruto, d.nav_curso_deg,
                               d.nav_vel_kmh, d.nav_has, cal >= 3,
                               ahora, &cambio);

    /* Aprendido: una sola linea, y solo la primera vez (o tras un borrado). */
    if (!antes && s_cal.valido) {
        ESP_LOGI(TAG, "offset de brujula aprendido con el GPS: %+.2f grados",
                 (float)s_cal.offset_centi / 100.0f);
    }

    if (!cambio) return;

    /* Guardar en flash es caro (y esta tarea es la de LVGL): solo cuando el
     * cambio merece la pena o cuando toca por tiempo. */
    int32_t dif = (int32_t)s_cal.offset_centi - (int32_t)s_guardado_centi;
    if (dif < 0) dif = -dif;
    if (s_hay_guardado && dif <= COMPASS_GUARDAR_DIF_CENTI &&
        (ahora - s_guardado_ms) < COMPASS_GUARDAR_CADA_MS) {
        return;
    }

    if (!nvs_guardar(s_cal.offset_centi)) return;
    s_guardado_centi = s_cal.offset_centi;
    s_hay_guardado   = true;
    s_guardado_ms    = ahora;
    ESP_LOGI(TAG, "offset de brujula corregido y guardado: %+.2f grados",
             (float)s_cal.offset_centi / 100.0f);
}

bool compass_olvidar(void)
{
    /* Primero la RAM: aunque la NVS falle, la correccion deja de aplicarse en
     * el acto y se vuelve a aprender. El orden importa poco, pero si se
     * borrara solo la NVS y no la RAM, el offset seguiria puesto hasta
     * reiniciar y el boton pareceria no hacer nada. */
    compass_calculo_olvidar(&s_cal);

    nvs_handle_t h;
    esp_err_t e = nvs_open(COMPASS_NVS_NS, NVS_READWRITE, &h);
    if (e == ESP_OK) {
        e = nvs_erase_key(h, COMPASS_NVS_KEY);
        /* Que no este guardado no es un fallo: es que ya no habia nada. */
        if (e == ESP_ERR_NVS_NOT_FOUND) e = ESP_OK;
        if (e == ESP_OK) e = nvs_commit(h);
        nvs_close(h);
    }

    s_guardado_centi = 0;
    s_hay_guardado   = false;
    s_guardado_ms    = esp_timer_get_time() / 1000;

    if (e != ESP_OK) {
        ESP_LOGW(TAG, "offset olvidado en RAM, pero la NVS no dejo borrarlo (%s)",
                 esp_err_to_name(e));
        return false;
    }
    ESP_LOGI(TAG, "offset de brujula olvidado: se aprendera de nuevo circulando");
    return true;
}

float compass_aplicar(float rumbo_bruto)
{
    return compass_calculo_aplicar(&s_cal, rumbo_bruto);
}

int16_t compass_offset_centi(void)
{
    return s_cal.offset_centi;
}

bool compass_valido(void)
{
    return s_cal.valido;
}
