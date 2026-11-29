// config_storage.c
#include "config_storage.h"
#include "esp_log.h"
#include "esp_mac.h"   /* esp_read_mac: la MAC de esta pantalla va en el id */
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <string.h>
#include <ctype.h>
#include <stdlib.h>   /* malloc/free: leer un blob mas largo que la struct */

static const char *TAG = "config_storage";

#define BRIGHTNESS_NAMESPACE "display"
#define BRIGHTNESS_KEY       "brightness"
/* Nivel MINIMO elegido en Configuracion (5..80 %): es el nivel al que baja el
 * doble toque. Distinto de BRIGHTNESS_KEY, que es el nivel en el que se quedo la
 * pantalla (y que no se aplica al arrancar). */
#define BRILLO_MIN_KEY       "brillo_min"
#define SALIDA_NAMESPACE      "salida"
#define SALIDA_OFFS_KEY       "offs"
#define SALIDA_ESTADO_KEY     "estado"
#define SALIDA_VIDA_KEY       "vida"
#define SALIDA_VIDA_OFF_KEY   "vida_off"   /* desfase con el que se tomo la marca (A2-03) */
#define SALIDA_KM_KEY         "ult_km"
#define TILT_NAMESPACE        "tilt"
#define TILT_PITCH_KEY        "pitch_off"
#define TILT_ROLL_KEY         "roll_off"
#define WIFI_NAMESPACE        "wifi"
#define WIFI_SSID_KEY         "ssid"
#define WIFI_PASS_KEY         "password"
#define TRIP_NAMESPACE        "viaje"
#define TRIP_BLOB_KEY         "estado"   /* activo+destino+n_eventos, ver save_trip_inicio() */
#define TRIP_SEQ_KEY          "seq"      /* fuera del blob: propio, ya atomico (ver next_trip_seq) */
/* Credenciales del PORTAL de la P4 (no del Wi-Fi): desde el 21-ago-2026 el
 * portal exige Basic Auth tambien en el nivel abierto, y el satelite escribe
 * en el. Se tecleaan una vez en Ajustes; se leen en la P4, Ajustes -> Wi-Fi. */
#define PORTAL_USER_KEY       "http_user"
#define PORTAL_PASS_KEY       "http_pass"
#define PARADA_NAMESPACE      "parada"
#define PARADA_BLOB_KEY       "estado"   /* blob unico, ver el comentario de save_parada_abierta() */
/* Token de ESTA pantalla para el 'forzar' de la P4 (tanda 2, 20-oct-2026). Lo
 * da la P4 en la respuesta del 'inicio' y solo sirve para que esta pantalla
 * pueda cerrar o apartar el viaje que quiza esta grabando la otra. */
#define PANTALLA_NAMESPACE    "pantalla"
#define PANTALLA_TOKEN_KEY    "token"

esp_err_t load_brightness(uint8_t *brightness_out) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(BRIGHTNESS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_get_u8(h, BRIGHTNESS_KEY, brightness_out);
    if (err != ESP_OK) {
        /* 100 = BRILLO_ALTO (main/brillo.h): este componente no ve los headers
         * de main, asi que el valor va aqui a pelo -- si cambia BRILLO_ALTO,
         * cambia esto tambien. Antes se grababa 5 (el arranque del fork viejo),
         * que brillo.c rechaza y reescribe: dejaba la pantalla casi apagada. */
        *brightness_out = 100; // default: BRILLO_ALTO
        nvs_set_u8(h, BRIGHTNESS_KEY, *brightness_out);
        nvs_commit(h);
    }
    nvs_close(h);
    return ESP_OK;
}

esp_err_t save_brightness(uint8_t brightness) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(BRIGHTNESS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(h, BRIGHTNESS_KEY, brightness);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t load_brillo_min(uint8_t *out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    /* 80 = el defecto historico (el rango util medido empieza ahi, ver
     * brillo.h). Si no hay nada guardado no es un error: se devuelve el. */
    *out = 80;
    nvs_handle_t h;
    if (nvs_open(BRIGHTNESS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return ESP_OK;
    uint8_t v = 0;
    if (nvs_get_u8(h, BRILLO_MIN_KEY, &v) == ESP_OK) *out = v;
    nvs_close(h);
    return ESP_OK;
}

esp_err_t save_brillo_min(uint8_t pct)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(BRIGHTNESS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(h, BRILLO_MIN_KEY, pct);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

/* === Salida en curso ====================================================== */

/* Un unico blob con todo el estado. De una sola escritura: si se va la
 * corriente a mitad, NVS deja el valor anterior entero en vez de un estado
 * mezclado (media salida con eventos de la otra). Con una clave por campo eso
 * no estaria garantizado, y aqui la corriente se va constantemente. */
esp_err_t load_salida_blob(void *out, size_t *len)
{
    if (!out || !len) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(SALIDA_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) return err;
    err = nvs_get_blob(h, SALIDA_ESTADO_KEY, out, len);
    nvs_close(h);
    return err;
}

esp_err_t save_salida_blob(const void *data, size_t len)
{
    if (!data || len == 0) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(SALIDA_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(h, SALIDA_ESTADO_KEY, data, len);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

/* Los desfases horarios con los que se abrio cada tramo (B19, auditoria del
 * 27-oct-2026). Clave aparte del blob grande A PROPOSITO: asi un firmware nuevo
 * no tiene que cambiar la forma de 'salida', y uno viejo sigue leyendo su estado
 * sin enterarse de que esto existe. Si la clave no esta (firmware anterior), el
 * que llama se queda con "no se sabe" y usa el calculo de siempre. */
esp_err_t load_salida_offs(int8_t *out, size_t n)
{
    if (!out || n == 0) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(SALIDA_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) return err;
    size_t len = n;
    err = nvs_get_blob(h, SALIDA_OFFS_KEY, out, &len);
    nvs_close(h);
    if (err == ESP_OK && len != n) return ESP_ERR_INVALID_SIZE;
    return err;
}

esp_err_t save_salida_offs(const int8_t *offs, size_t n)
{
    if (!offs || n == 0) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(SALIDA_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(h, SALIDA_OFFS_KEY, offs, n);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

uint32_t load_ultimo_km(void)
{
    nvs_handle_t h;
    uint32_t v = 0;
    if (nvs_open(SALIDA_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return 0;
    nvs_get_u32(h, SALIDA_KM_KEY, &v);
    nvs_close(h);
    return v;
}

esp_err_t save_ultimo_km(uint32_t km)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(SALIDA_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_u32(h, SALIDA_KM_KEY, km);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

uint32_t load_salida_vida(int8_t *off_quince_out)
{
    nvs_handle_t h;
    uint32_t v = 0;
    if (off_quince_out) *off_quince_out = INT8_MIN;   /* "no se sabe" (RELOJ_OFF_DESCONOCIDO) */
    if (nvs_open(SALIDA_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return 0;
    nvs_get_u32(h, SALIDA_VIDA_KEY, &v);
    if (off_quince_out) {
        /* A2-03 (auditoria del 29-nov-2026): el desfase viaja junto a la marca
         * para poder corregir el hueco cuando el cambio de hora ocurrio con la
         * pantalla apagada. Sin la clave (firmware anterior), INT8_MIN. */
        int8_t off = 0;
        if (nvs_get_i8(h, SALIDA_VIDA_OFF_KEY, &off) == ESP_OK) *off_quince_out = off;
    }
    nvs_close(h);
    return v;
}

esp_err_t save_salida_vida(uint32_t epoch_local, int8_t off_quince)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(SALIDA_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    /* Los dos valores en el MISMO commit: o estan los dos o no esta ninguno
     * (un corte entre las dos escrituras no deja una marca sin su desfase). */
    err = nvs_set_u32(h, SALIDA_VIDA_KEY, epoch_local);
    if (err == ESP_OK) err = nvs_set_i8(h, SALIDA_VIDA_OFF_KEY, off_quince);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t load_tilt_calibration(int16_t *pitch_offset_centi, int16_t *roll_offset_centi)
{
    if (!pitch_offset_centi || !roll_offset_centi) return ESP_ERR_INVALID_ARG;

    nvs_handle_t h;
    esp_err_t err = nvs_open(TILT_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) {
        /* Namespace aun no existe -> sin calibrar todavia, no es un error. */
        *pitch_offset_centi = 0;
        *roll_offset_centi  = 0;
        return ESP_OK;
    }

    int16_t p = 0, r = 0;
    nvs_get_i16(h, TILT_PITCH_KEY, &p);
    nvs_get_i16(h, TILT_ROLL_KEY, &r);
    nvs_close(h);

    *pitch_offset_centi = p;
    *roll_offset_centi  = r;
    return ESP_OK;
}

esp_err_t load_tilt_bno_calib(uint8_t *calib, size_t len)
{
    if (!calib || len == 0) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(TILT_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) return err;
    size_t n = len;
    err = nvs_get_blob(h, "bno_cal", calib, &n);
    nvs_close(h);
    return (err == ESP_OK && n == len) ? ESP_OK : ESP_ERR_NOT_FOUND;
}

esp_err_t save_tilt_bno_calib(const uint8_t *calib, size_t len)
{
    if (!calib || len == 0) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(TILT_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(h, "bno_cal", calib, len);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t erase_tilt_bno_calib(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(TILT_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_erase_key(h, "bno_cal");
    if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;   /* ya no estaba: vale igual */
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t load_tilt_sensor(uint8_t *tipo)
{
    if (!tipo) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(TILT_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) { *tipo = 0; return err; }
    *tipo = 0;
    err = nvs_get_u8(h, "sensor", tipo);
    nvs_close(h);
    return (err == ESP_OK) ? ESP_OK : ESP_ERR_NOT_FOUND;
}

esp_err_t save_tilt_sensor(uint8_t tipo)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(TILT_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(h, "sensor", tipo);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t save_tilt_calibration(int16_t pitch_offset_centi, int16_t roll_offset_centi)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(TILT_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_i16(h, TILT_PITCH_KEY, pitch_offset_centi);
    if (err == ESP_OK) err = nvs_set_i16(h, TILT_ROLL_KEY, roll_offset_centi);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

/* activo+destino+n_eventos en un blob unico: antes eran 3 claves sueltas
 * (activo/destino/n_ev) con su propio nvs_commit cada una, y arrancar o
 * terminar un viaje encadenaba 2-3 de esas llamadas seguidas. Un apagon entre
 * medias -- el contacto se corta a menudo con la 3.5" en marcha -- podia dejar
 * activo=true con destino="" (o al reves): el arranque siguiente pintaba un
 * viaje fantasma o perdia uno real. Con el blob, iniciar/terminar es una
 * escritura sola. seq queda FUERA a proposito (ver next_trip_seq): se llama
 * por cada apunte, mucho mas a menudo que inicio/fin, y ya era atomico por si
 * solo -- meterlo aqui multiplicaria las escrituras sin arreglar nada.
 * Detectado auditando el 07-sep-2026. */
typedef struct {
    uint8_t  activo;
    char     destino[24];
    uint32_t n_eventos;
    /* DESTINO NUEVO, pedido A MITAD DE VIAJE (13-oct-2026). Vacio = no se ha
     * cambiado. Va en el MISMO blob a proposito: asi se guarda y se lee con el
     * resto del estado del viaje y no puede quedar descuadrado con el.
     *
     * OJO AL AMPLIAR EL BLOB: un blob viejo (mas corto) se lee bien porque
     * trip_blob_load() pone a cero antes y NVS devuelve el tamano guardado; el
     * campo nuevo sale vacio, que es justo lo que significa "sin cambio". */
    char     destino_nuevo[24];
    /* VERSION AL FINAL, y no al principio, a proposito: un blob de antes de
     * hoy empieza por 'activo' (0 o 1), asi que un campo de version delante se
     * leeria como una version inventada. Al final, un blob viejo (mas corto) se
     * lee con la version a 0 = "de antes de que hubiera version", que es la
     * verdad. Ver save_trip_destino_nuevo() para el otro cabo. */
    uint8_t  version;
} trip_blob_t;

#define TRIP_BLOB_VERSION 1

/* Devuelve si se ha podido LEER el estado de verdad.
 *
 * Antes esto se tragaba cualquier error y devolvia ESP_OK con todo a cero, y
 * eso era peligroso: un blob ilegible (p.ej. INVALID_LENGTH por bajar de
 * firmware, que deja un blob mas largo del que cabe en esta struct) se
 * traducia en "no hay viaje, cero eventos", y el siguiente
 * save_trip_destino_nuevo() GRABABA esos ceros encima -- con el blob de
 * 'salida' diciendo que el viaje sigue en marcha. Entonces el fin mandaba
 * eventos:1 y la P4 daba el viaje por COMPLETO sin serlo (auditoria del
 * 13-oct-2026, hallazgo M7). */
static esp_err_t trip_blob_load(trip_blob_t *out)
{
    memset(out, 0, sizeof(*out));
    out->version = TRIP_BLOB_VERSION;
    nvs_handle_t h;
    esp_err_t err = nvs_open(TRIP_NAMESPACE, NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;   /* sin viaje: todo a cero */
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "trip_blob: no puedo abrir la NVS (%s)", esp_err_to_name(err));
        return err;
    }
    /* UN BLOB MAS LARGO NO ES UN ERROR (auditoria del 27-oct-2026, hallazgo
     * cab5-core-01): con nvs_get_blob y un buffer del tamano de ESTA struct, un
     * blob grabado por un firmware mas nuevo devuelve INVALID_LENGTH y NO COPIA
     * NI UN BYTE (verificado en nvs_api.cpp del IDF 5.5.5), asi que la pantalla
     * se quedaba sin poder abrir, cerrar ni contar (el RELEVO documenta que ya
     * ha pasado al grabar un binario viejo encima) y encima sin una linea que lo
     * explicase. El arreglo del 14-oct pretendia esto mismo pero solo valia
     * para el blob MAS CORTO: ahora se pregunta el tamano y se lee el blob
     * entero en un temporal, y despues se copian los primeros bytes (los campos
     * que conocemos van delante). */
    size_t len = 0;
    esp_err_t g = nvs_get_blob(h, TRIP_BLOB_KEY, NULL, &len);
    if (g == ESP_OK && len <= sizeof(*out)) {
        /* CABE: se lee directo en la struct (el caso normal de siempre). */
        size_t copiar = sizeof(*out);
        g = nvs_get_blob(h, TRIP_BLOB_KEY, out, &copiar);
        if (g == ESP_OK) len = copiar;
    } else if (g == ESP_OK) {
        /* MAS LARGO QUE LA STRUCT: nvs_get_blob() con un buffer mas corto que el
         * blob devuelve INVALID_LENGTH SIN COPIAR NADA, asi que hay que leerlo
         * ENTERO en un temporal del tamano real (con tope de cordura) y copiar
         * luego el prefijo util. */
        if (len > 512) {   /* mas que eso no es un blob de este proyecto */
            g = ESP_ERR_INVALID_SIZE;
        } else {
            uint8_t *tmp = malloc(len);
            if (!tmp) {
                /* Sin memoria no se puede leer: se dice y se devuelve error, que
                 * es lo que impide grabarlo por vacio encima. */
                nvs_close(h);
                ESP_LOGE(TAG, "trip_blob: sin memoria para leer %u B del estado "
                              "del viaje: NO lo tomo por vacio, que grabarlo "
                              "encima perderia la cuenta de eventos",
                         (unsigned)len);
                memset(out, 0, sizeof(*out));
                return ESP_ERR_NO_MEM;
            }
            size_t leido = len;
            g = nvs_get_blob(h, TRIP_BLOB_KEY, tmp, &leido);
            if (g == ESP_OK) {
                memcpy(out, tmp, sizeof(*out));
                len = leido;
            }
            free(tmp);
        }
    } else if (g == ESP_ERR_NVS_TYPE_MISMATCH || g == ESP_ERR_NVS_INVALID_LENGTH) {
        g = ESP_ERR_NVS_INVALID_LENGTH;   /* se trata abajo, con su log */
    }
    nvs_close(h);
    if (g == ESP_ERR_NVS_NOT_FOUND) {                  /* primera vez: sin viaje */
        memset(out, 0, sizeof(*out));
        out->version = TRIP_BLOB_VERSION;
        return ESP_OK;
    }
    if (g != ESP_OK) {
        ESP_LOGE(TAG, "trip_blob: no puedo leer el estado del viaje (%s): NO lo "
                      "tomo por vacio, que grabarlo encima perderia la cuenta de "
                      "eventos", esp_err_to_name(g));
        memset(out, 0, sizeof(*out));
        return g;
    }
    /* LA VERSION SE DEDUCE DEL TAMANO LEIDO, no se pone a 1 antes de leer: un
     * blob guardado por un firmware anterior es mas CORTO, y nvs_get_blob solo
     * copia sus bytes -- el campo del final se quedaba con lo que hubiera puesto
     * el memset (o sea TRIP_BLOB_VERSION), asi que un blob viejo se declaraba
     * "de la version nueva". Revision del 13-oct-2026; hoy nadie lee el campo,
     * pero es la trampa que se pondria el dia que alguien amplie el blob. */
    out->version = (len >= sizeof(*out)) ? TRIP_BLOB_VERSION : 0;
    return ESP_OK;
}

static esp_err_t trip_blob_save(const trip_blob_t *in)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(TRIP_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(h, TRIP_BLOB_KEY, in, sizeof(*in));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

/* Como load_trip_activo(), pero distingue "no hay viaje" de "no se pudo leer"
 * (auditoria del 14-oct-2026): con el blob ilegible, load_trip_activo() devuelve
 * false y la reconciliacion del arranque lo interpretaba como "aqui no hay
 * viaje" y volvia a marcar el inicio -- n_eventos a 1 -- sobre un viaje que SI
 * existia, con lo que el fin mandaba un contador falsamente corto y la P4 daba
 * por COMPLETO un viaje al que le faltaban apuntes. Devuelve 1 activo, 0 no
 * activo, -1 no se pudo leer (no se toca nada y se reintenta). */
int load_trip_activo_estado(void)
{
    trip_blob_t b;
    if (trip_blob_load(&b) != ESP_OK) return -1;
    return b.activo ? 1 : 0;
}

/* Destino del viaje en curso. Es lo que da nombre a la carpeta en la SD de la
 * P4, asi que se guarda aqui tambien: si la 3.5" se reinicia a media entrega,
 * tiene que poder repetir el mismo nombre y no crear una carpeta nueva. */
esp_err_t load_trip_destino(char *out, size_t *len)
{
    if (!out || !len) return ESP_ERR_INVALID_ARG;
    trip_blob_t b;
    trip_blob_load(&b);
    snprintf(out, *len, "%s", b.destino);
    *len = strlen(out) + 1;
    return ESP_OK;
}

/* Destino nuevo pedido a mitad de viaje. Se guarda en cuanto se teclea, para
 * que un apagon (de la cabina o de la P4) no se lleve el nombre por delante. */
esp_err_t save_trip_destino_nuevo(const char *destino)
{
    trip_blob_t b;
    /* SI NO SE HA PODIDO LEER, NO SE GRABA: guardar aqui seria escribir ceros
     * (activo=0, n_eventos=0) sobre un viaje que sigue abierto, y la P4 daria
     * el viaje por completo con eventos:1. Antes se hacia justo eso. */
    esp_err_t e = trip_blob_load(&b);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "no guardo el destino nuevo: el estado del viaje no se ha "
                      "podido leer");
        return e;
    }
    snprintf(b.destino_nuevo, sizeof(b.destino_nuevo), "%s", destino ? destino : "");
    b.version = TRIP_BLOB_VERSION;
    return trip_blob_save(&b);
}

esp_err_t load_trip_destino_nuevo(char *out, size_t len)
{
    if (!out || !len) return ESP_ERR_INVALID_ARG;
    trip_blob_t b;
    trip_blob_load(&b);
    snprintf(out, len, "%s", b.destino_nuevo);
    return ESP_OK;
}

esp_err_t save_trip_inicio(const char *destino)
{
    trip_blob_t b = {0};
    b.activo = 1;
    snprintf(b.destino, sizeof(b.destino), "%s", destino ? destino : "");
    b.destino_nuevo[0] = 0;   /* el cambio de destino es del viaje que empieza */
    b.n_eventos = 1;   /* el inicio ya cuenta */
    return trip_blob_save(&b);
}

esp_err_t save_trip_fin(void)
{
    trip_blob_t b;
    /* SI NO SE HA PODIDO LEER, NO SE GRABA: escribir aqui seria dejar el estado
     * del viaje a ceros (activo=0, n_eventos=0) sobre un viaje que sigue
     * abierto. La P4 daria el viaje por COMPLETO con eventos:1. Revision del
     * 13-oct-2026: el arreglo se habia quedado solo en
     * save_trip_destino_nuevo(). */
    esp_err_t leido = trip_blob_load(&b);
    if (leido != ESP_OK) {
        ESP_LOGE(TAG, "%s: no grabo, el estado del viaje no se ha podido leer", __func__);
        return leido;
    }   /* conservar n_eventos: lo resetea el proximo inicio */
    b.activo = 0;
    b.destino[0] = '\0';
    return trip_blob_save(&b);
}

/* Contador de apuntes, CRECIENTE Y SIN HUECOS: es lo que permite a la P4
 * descartar duplicados cuando un reintento llega dos veces. Persistente porque
 * la 3.5" se apaga con el contacto constantemente. Fuera del blob de arriba
 * (ver el comentario de trip_blob_t). */
uint32_t next_trip_seq(void)
{
    nvs_handle_t h;
    uint32_t v = 0;
    /* REINTENTO, y el 0 deja de ser un id valido (auditoria del 13-oct-2026).
     * Un fallo puntual de nvs_open devolvia 0, y con id 0 la P4 se SALTABA la
     * comprobacion de duplicados (id_ya_aplicado solo mira ids != 0): si se
     * perdia el 200, el reintento volvia a aplicarse y el importe se sumaba
     * DOS veces. Los ids de verdad empiezan en 1. */
    esp_err_t abierto = ESP_FAIL;
    for (int i = 0; i < 3 && abierto != ESP_OK; i++) {
        abierto = nvs_open(TRIP_NAMESPACE, NVS_READWRITE, &h);
        if (abierto != ESP_OK) vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (abierto != ESP_OK) {
        ESP_LOGE(TAG, "next_trip_seq: no puedo abrir la NVS (%s): devuelvo 0, "
                      "que NO es un id valido y la P4 rechazara",
                 esp_err_to_name(abierto));
        return 0;
    }
    nvs_get_u32(h, TRIP_SEQ_KEY, &v);
    /* SI EL COMMIT FALLA, EL ID NO SE PUEDE REUTILIZAR (tanda 2 de la auditoria
     * del 18-oct-2026). El valor de la NVS no avanza, y la siguiente llamada
     * volvia a repartir el MISMO id: dos apuntes distintos con el mismo id, el
     * anillo de la P4 contesta "duplicado" al segundo y el apunte se pierde SIN
     * ERROR. Con la cache en RAM, la unicidad no depende del commit: el id que
     * se ha devuelto una vez no se vuelve a dar en esta sesion. */
    static uint32_t s_ultimo_seq;
    if (v < s_ultimo_seq) v = s_ultimo_seq;
    v++;
    s_ultimo_seq = v;
    esp_err_t err = nvs_set_u32(h, TRIP_SEQ_KEY, v);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    /* Si esto falla, el numero devuelto NO ha quedado grabado: un apagon
     * ahora mismo (el contacto se corta a menudo con la 3.5" en marcha) hace
     * que el siguiente arranque vuelva a repartir este mismo id. No hay forma
     * barata de evitarlo del todo aqui, pero al menos que quede en el log en
     * vez de fallar en silencio -- es lo que explica un "duplicado" raro en
     * la P4 semanas despues. */
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "next_trip_seq: no se pudo grabar %lu (%s) -- riesgo de "
                      "id repetido si hay un apagon antes del proximo commit",
                 (unsigned long)v, esp_err_to_name(err));
    }

    /* EL ID LLEVA LA MAC DE ESTA PANTALLA EN LOS 8 BITS DE ARRIBA.
     *
     * Hacia falta con DOS cabinas (la 3,5" y la de 5", que es el montaje que se
     * quiere): cada una lleva su propio contador y las dos empiezan en 1, asi que
     * sus ids chocaban. La P4 identifica los apuntes por id (anillo de 64, que se
     * vacia en cada `inicio`), de modo que un apunte de una pantalla podia caer en
     * el anillo de la otra y descartarse como "duplicado" con un 200: la cabina lo
     * borraba de su cola y el dato se perdia SIN QUE NADIE SE ENTERE. Paso en la
     * auditoria de comunicacion del 13-oct-2026.
     *
     * Con los 8 bits altos de la MAC (y 24 bits de contador, 16 millones de
     * apuntes por pantalla) los dos espacios de ids son disjuntos salvo que las
     * dos MAC coincidan en ese byte (1/256, y solo importa si ademas coinciden
     * los contadores). NO hace falta tocar la P4 ni el protocolo: alli el id es
     * un numero opaco que solo se compara. Y no obliga a grabar las dos cabinas a
     * la vez: cada una puede actualizarse por su cuenta. */
    uint8_t mac[6] = {0};
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK) {
        uint32_t con_mac = ((uint32_t)mac[5] << 24) | (v & 0x00FFFFFFu);
        if (con_mac != 0) return con_mac;   /* 0 sigue sin ser un id valido */
    }
    return v;
}

/* Cuantos apuntes ha GENERADO este viaje, contando el inicio.
 *
 * Se cuenta lo generado y NO lo entregado, y esa es la clave: si un apunte no
 * llega a encolarse (cola llena, fallo de NVS), el contador sube igual y la P4
 * vera que le faltan. Si contaramos solo lo encolado, un apunte perdido cuadraria
 * las cuentas y el viaje se daria por completo sin serlo -- justo lo que este
 * contador existe para impedir.
 *
 * DICE SI SE PUDO LEER (tanda 2 de la auditoria del 18-oct-2026), y por eso ya no
 * hay un trip_eventos_get() que devuelva solo el numero: ese devolvia 0 cuando el
 * blob no se podia leer, y el que cerraba le sumaba 1 y mandaba "eventos":1 --
 * "hay un evento" -- aunque faltaran apuntes, con lo que la P4 daba el viaje por
 * COMPLETO y sin marca. Si no se sabe, se dice que no se sabe: el fin va sin
 * 'eventos' y la P4 lo marca "SIN VERIFICAR". */
bool trip_eventos_get_ok(uint32_t *out)
{
    trip_blob_t b;
    if (trip_blob_load(&b) != ESP_OK) return false;   /* ilegible: no se inventa */
    if (out) *out = b.n_eventos;
    return true;
}

uint32_t trip_eventos_inc(void)
{
    trip_blob_t b;
    /* NO SE INCREMENTA A CIEGAS: si el estado no se ha podido leer, grabar el
     * incremento dejaria el blob a ceros con n_eventos=1, y el fin mandaria
     * "eventos:1" -- la P4 daria el viaje por COMPLETO sin serlo (revision del
     * 13-oct-2026: el arreglo se habia quedado solo en save_trip_destino_nuevo).
     * Se devuelve lo que haya (0 si no se pudo leer) y se avisa. */
    esp_err_t leido = trip_blob_load(&b);
    if (leido != ESP_OK) {
        ESP_LOGE(TAG, "trip_eventos_inc: estado del viaje ilegible (%s): NO "
                      "cuento este apunte; la P4 vera el viaje corto",
                 esp_err_to_name(leido));
        return 0;
    }
    b.n_eventos++;
    esp_err_t err = trip_blob_save(&b);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "trip_eventos_inc: no se pudo grabar %lu (%s) -- el "
                      "'esperados' que vera la P4 puede quedar corto",
                 (unsigned long)b.n_eventos, esp_err_to_name(err));
    }
    return b.n_eventos;
}

esp_err_t load_portal_creds(char *user_out, size_t *user_len,
                            char *pass_out, size_t *pass_len)
{
    if (!user_out || !user_len || !pass_out || !pass_len) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(WIFI_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) return err;
    err = nvs_get_str(h, PORTAL_USER_KEY, user_out, user_len);
    if (err == ESP_OK) err = nvs_get_str(h, PORTAL_PASS_KEY, pass_out, pass_len);
    nvs_close(h);
    return err;
}

esp_err_t save_portal_creds(const char *user, const char *pass)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(WIFI_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_str(h, PORTAL_USER_KEY, user ? user : "");
    if (err == ESP_OK) err = nvs_set_str(h, PORTAL_PASS_KEY, pass ? pass : "");
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t load_parada_abierta(parada_abierta_t *out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));

    nvs_handle_t h;
    esp_err_t err = nvs_open(PARADA_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) return ESP_OK;   /* nunca hubo parada; no es un error */

    size_t len = sizeof(*out);
    parada_abierta_t tmp;
    if (nvs_get_blob(h, PARADA_BLOB_KEY, &tmp, &len) == ESP_OK && len == sizeof(tmp)) {
        *out = tmp;
    }
    nvs_close(h);

    /* Sin hora de inicio no hay forma de contar el tiempo, asi que una parada
     * asi se da por no abierta en vez de quedarse colgada para siempre
     * preguntando lo que no se puede responder. */
    out->abierta = out->abierta && (out->epoch_inicio > 0);
    return ESP_OK;
}

/* (save_parada_abierta() SE QUITO el 29-oct-2026, auditoria X14: no la llamaba
 * nadie desde que la parada abierta la lleva el blob del viaje. load_ y clear_
 * se quedan porque la reconciliacion del arranque de la 5" todavia las usa; con
 * nada que grabe, el blob solo puede estar vacio y load devuelve NOT_FOUND, que
 * el llamante ya trata como "no hay parada". El blob unico con un solo commit
 * sigue siendo el criterio de load_/clear_: no volver a 5 claves sueltas.) */

esp_err_t clear_parada_abierta(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(PARADA_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_erase_key(h, PARADA_BLOB_KEY);
    if (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t load_wifi_config(char *ssid_out, size_t *ssid_len,
                           char *pass_out, size_t *pass_len)
{
    if (!ssid_out || !ssid_len || !pass_out || !pass_len) return ESP_ERR_INVALID_ARG;

    nvs_handle_t h;
    esp_err_t err = nvs_open(WIFI_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) {
        /* Namespace aun no existe -> primer arranque, NVS vacia. */
        return err;
    }

    err = nvs_get_str(h, WIFI_SSID_KEY, ssid_out, ssid_len);
    if (err != ESP_OK) {
        nvs_close(h);
        return err;
    }
    err = nvs_get_str(h, WIFI_PASS_KEY, pass_out, pass_len);
    nvs_close(h);
    return err;
}

/* ── CERROJO DE ESCRITURA (02-nov-2026, revision independiente) ─────────────
 *
 * save_wifi_config escribe SSID, clave y commit en tres llamadas. Hasta ahora
 * solo la llamaba la tarea de LVGL (al guardar en Ajustes), pero desde que la
 * cabina apunta sola el nombre del AP que funciona (udp_rx.c) hay DOS tareas
 * escribiendo: si se cruzan, en la NVS puede quedar la pareja mezclada (SSID de
 * una y clave de otra) y la pantalla se queda sin P4 al arrancar. Un mutex
 * alrededor de las tres llamadas lo cierra; es barato y solo se coge al guardar
 * (no en cada lectura). */
static SemaphoreHandle_t s_wifi_nvs_mtx = NULL;

/* Se crea UNA vez, desde config_storage_init() (arranque, una sola tarea).
 * Revision independiente del 02-nov-2026: antes se creaba al primer guardado con
 * doble comprobacion, y dos tareas podian crear dos mutex y quedarse cada una con
 * uno distinto justo en el primer guardado concurrente, que es el que hay que
 * proteger. */
void config_storage_nvs_lock_init(void)
{
    if (!s_wifi_nvs_mtx) s_wifi_nvs_mtx = xSemaphoreCreateMutex();
}

static void wifi_nvs_lock(void)
{
    if (!s_wifi_nvs_mtx) config_storage_nvs_lock_init();
    if (s_wifi_nvs_mtx) xSemaphoreTake(s_wifi_nvs_mtx, portMAX_DELAY);
}

static void wifi_nvs_unlock(void)
{
    if (s_wifi_nvs_mtx) xSemaphoreGive(s_wifi_nvs_mtx);
}

esp_err_t save_wifi_config(const char *ssid, const char *pass)
{
    if (!ssid || !pass) return ESP_ERR_INVALID_ARG;
    /* Un SSID VACIO no es una red y no se guarda (16-oct-2026). Esta capa es la
     * que decide que es una configuracion "leible despues", y guardar la cadena
     * vacia la dejaba perfectamente leible pero inutil: el driver no se asocia a
     * nada, y el que lee (udp_rx.c) no puede distinguir "guardado" de "sin
     * configurar". Se rechaza aqui, ademas de en udp_rx_set_credentials(). */
    if (ssid[0] == '\0') return ESP_ERR_INVALID_ARG;
    /* Y UNA CLAVE VACIA TAMPOCO (auditoria del 27-oct-2026, hallazgo
     * cab5-core-02): aqui se asocia siempre con WPA2-PSK (threshold.authmode en
     * udp_rx.c), que exige 8..63 bytes; la clave vacia o corta se guardaba
     * "bien" y dejaba la pantalla sin P4 en el arranque siguiente, porque el
     * fallback de fabrica solo miraba el SSID. Se rechaza aqui, en el mismo
     * sitio y por la misma razon que el SSID vacio. */
    if (strlen(pass) < 8) return ESP_ERR_INVALID_ARG;

    /* LAS TRES A LA VEZ, bajo el cerrojo (ver s_wifi_nvs_mtx): si dos tareas
     * guardan a la vez, la NVS se queda con una pareja mezclada. */
    wifi_nvs_lock();
    nvs_handle_t h;
    esp_err_t err = nvs_open(WIFI_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_str(h, WIFI_SSID_KEY, ssid);
        if (err == ESP_OK) err = nvs_set_str(h, WIFI_PASS_KEY, pass);
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    wifi_nvs_unlock();
    return err;
}

/* === Token de esta pantalla (tanda 2, 20-oct-2026) ======================== */

/* Un token de pantalla son 32 digitos hex (16 bytes en hex). Cualquier otra
 * cosa es "no hay token": vale mas no mandar nada que mandar basura que la P4
 * acabe comparando. */
static bool token_hex32(const char *t)
{
    if (!t || strlen(t) != 32) return false;
    for (int i = 0; i < 32; i++)
        if (!isxdigit((unsigned char)t[i])) return false;
    return true;
}

bool load_pantalla_token(char *out, size_t n)
{
    if (!out || n < 33) return false;
    out[0] = 0;
    nvs_handle_t h;
    if (nvs_open(PANTALLA_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return false;
    char tok[33] = {0};
    size_t len = sizeof(tok);
    bool vale = (nvs_get_str(h, PANTALLA_TOKEN_KEY, tok, &len) == ESP_OK) && token_hex32(tok);
    nvs_close(h);
    if (!vale) return false;
    /* A minusculas: la P4 lo genera y lo compara asi. */
    for (int i = 0; i < 32; i++)
        out[i] = (char)tolower((unsigned char)tok[i]);
    out[32] = 0;
    return true;
}

esp_err_t save_pantalla_token(const char *tok)
{
    if (!token_hex32(tok)) return ESP_ERR_INVALID_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(PANTALLA_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_str(h, PANTALLA_TOKEN_KEY, tok);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}
