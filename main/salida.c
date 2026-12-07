/* salida.c — implementacion del estado de la salida. Ver salida.h para el
 * porque; aqui solo van los detalles que no se adivinan leyendo el .h.
 *
 * TODO EL ESTADO SE TOCA DESDE LA TAREA DE LVGL y solo desde ahi, asi que no
 * lleva mutex. La unica excepcion es la marca de vida, que la escribe una tarea
 * propia y NO comparte nada con el estado: es otra clave de NVS y una variable
 * que nadie mas lee.
 */
#include "salida.h"
#include "reloj.h"
#include "config_storage.h"

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>   /* malloc/free: leer un estado guardado mas largo que s_st */
#include <time.h>

static const char *TAG = "salida";

/* Version del blob. Si algun dia cambia la forma de la estructura, subir esto
 * hace que lo viejo se descarte en vez de leerse torcido. */
#define SALIDA_BLOB_VERSION  2

typedef struct {
    uint8_t  version;
    uint8_t  tipo;                     /* salida_tipo_t */
    uint8_t  n_eventos;
    uint8_t  declarado;                /* solo se usa en SALIDA_PUNTUAL */
    uint32_t epoch_ini;
    char     nombre[SALIDA_NOMBRE_MAX];
    char     carpeta[SALIDA_CARPETA_MAX];
    salida_evento_t eventos[SALIDA_EVENTOS_MAX];
} salida_blob_t;

static salida_blob_t  s_st;
static salida_vista_t s_vista;

/* La marca de vida ANTERIOR a este arranque. Se lee una sola vez en
 * salida_init() y se guarda aqui, porque en cuanto la tarea de vida escriba la
 * primera marca el valor de NVS ya sera el de ahora y no el del apagon. */
static uint32_t s_vida_previa;
/* El desfase CON EL QUE SE TOMO la marca de vida (A2-03): sin el, la parada
 * olvidada que cruza un cambio de hora con la pantalla apagada sale con 1 h de
 * mas o de menos. RELOJ_OFF_DESCONOCIDO = marca de un firmware anterior. */
static int8_t s_vida_previa_off;
/* Desfases con los que se abrieron los tramos (B19): el de la salida y uno por
 * evento. RELOJ_OFF_DESCONOCIDO = no se sabe (NVS de una version anterior), y
 * entonces se usa el calculo de siempre.
 *
 * VAN DENTRO DEL BLOB, DETRAS DEL ESTADO (27-nov-2026). Antes se guardaban en su
 * propia clave de NVS, y eso dejaba una ventana entre las dos escrituras: si se
 * cortaba la corriente en medio, el blob quedaba con un evento abierto y sin su
 * desfase, y al cerrarlo despues de un cambio de hora la duracion salia 0 en vez
 * de los minutos reales. Escribiendolos en el MISMO commit que los eventos, la
 * ventana desaparece.
 *
 * El trailer va DETRAS y con marca para no cambiar la forma del blob: una
 * version anterior lee el prefijo que conoce y sigue funcionando (sin desfases,
 * como antes de B19). */
#define SALIDA_OFFS_MAGIC  0x5Au
typedef struct {
    uint8_t magic;
    int8_t  off_ini;
    int8_t  off_ev[SALIDA_EVENTOS_MAX];
} salida_offs_blob_t;

static int8_t s_off_ini = RELOJ_OFF_DESCONOCIDO;
static int8_t s_off_ev[SALIDA_EVENTOS_MAX];

/* Copia VIEJA de los desfases, en su propia clave. Ya no es la que manda (la
 * buena va dentro del blob, ver salida_offs_blob_t): se sigue escribiendo para
 * que una version anterior del firmware, si se vuelve a ella, los encuentre. */
static void offs_guardar(void)
{
    int8_t v[1 + SALIDA_EVENTOS_MAX];
    v[0] = s_off_ini;
    memcpy(&v[1], s_off_ev, sizeof(s_off_ev));
    esp_err_t err = save_salida_offs(v, sizeof(v));
    if (err != ESP_OK)
        ESP_LOGW(TAG, "no he podido guardar la copia vieja de los desfases (%s): "
                      "la buena es la que va dentro del estado", esp_err_to_name(err));
}

static bool     s_olvido_ya_contestado;

/* ── Persistencia ────────────────────────────────────────────────────────── */

static void guardar(void)
{
    s_st.version = SALIDA_BLOB_VERSION;
    /* ESTADO Y DESFASES EN EL MISMO COMMIT: si se corta la corriente aqui, o
     * estan los dos o no esta ninguno. */
    uint8_t buf[sizeof(s_st) + sizeof(salida_offs_blob_t)];
    salida_offs_blob_t off;
    off.magic   = SALIDA_OFFS_MAGIC;
    off.off_ini = s_off_ini;
    memcpy(off.off_ev, s_off_ev, sizeof(off.off_ev));
    memcpy(buf, &s_st, sizeof(s_st));
    memcpy(buf + sizeof(s_st), &off, sizeof(off));
    esp_err_t err = save_salida_blob(buf, sizeof(buf));
    if (err != ESP_OK) {
        /* No es cosmetico: si esto falla, al volver el contacto la pantalla no
         * sabra que dejo algo abierto y el apunte se pierde en silencio. */
        ESP_LOGE(TAG, "NO se pudo guardar el estado (%s): un apagon ahora "
                      "perderia la salida en curso", esp_err_to_name(err));
    }
}

#ifdef SALIDA_TEST
/* Solo para el arnes de host (test/sim_viaje_arnes.c): deja el blob guardado como
 * lo dejaba la version anterior, SIN el trailer de desfases, para poder probar
 * que un firmware viejo no cierra los tramos con 0 minutos. */
void salida_test_quitar_desfases_blob(void)
{
    static uint8_t buf[sizeof(s_st) + sizeof(salida_offs_blob_t)];
    size_t len = sizeof(buf);
    if (load_salida_blob(buf, &len) != ESP_OK) return;
    if (len <= sizeof(s_st)) return;
    save_salida_blob(buf, sizeof(s_st));
}

/* A2-01 en el blob (test del 29-nov-2026, lista §5 del informe): deja el
 * trailer de desfases con el MAGIC RASGADO, como quedaria si un apagon
 * cortara la escritura a mitad. Al arrancar debe cargarse como "no se sabe"
 * y las duraciones tienen que seguir sanas (ni 0 ni 1 h de mas). */
void salida_test_rasgar_trailer(void)
{
    static uint8_t buf[sizeof(s_st) + sizeof(salida_offs_blob_t)];
    size_t len = sizeof(buf);
    if (load_salida_blob(buf, &len) != ESP_OK) return;
    if (len < sizeof(s_st) + sizeof(salida_offs_blob_t)) return;
    buf[sizeof(s_st)] ^= 0xFF;      /* el magic 0x5A ya no es 0x5A */
    save_salida_blob(buf, len);
}
#endif

static void refrescar_vista(void)
{
    s_vista.tipo      = (salida_tipo_t)s_st.tipo;
    s_vista.nombre    = s_st.nombre;
    s_vista.carpeta   = s_st.carpeta;
    s_vista.epoch_ini = s_st.epoch_ini;
    s_vista.n_eventos = s_st.n_eventos;
    s_vista.eventos   = s_st.eventos;
    s_vista.declarado = s_st.declarado != 0;
}

/* ── La marca de vida ────────────────────────────────────────────────────── */

static void vida_task(void *arg)
{
    (void)arg;
    /* La primera al minuto de arrancar y no de inmediato: acota el error al
     * principio del trayecto sin escribir en cada encendido fallido. */
    vTaskDelay(pdMS_TO_TICKS(60 * 1000));
    for (;;) {
        uint32_t ahora;
        /* El desfase va CON la marca (A2-03): sin el, un cambio de hora con la
         * pantalla apagada dejaba la parada olvidada con 1 h de mas o de menos. */
        if (reloj_ahora(&ahora))
            save_salida_vida(ahora, reloj_off_quince_actual());
        vTaskDelay(pdMS_TO_TICKS(SALIDA_VIDA_PERIODO_MS));
    }
}

/* ── Arranque ────────────────────────────────────────────────────────────── */

void salida_init(void)
{
    /* ORDEN IMPORTANTE: leer la marca vieja ANTES de arrancar la tarea que la
     * pisa. Si se hace al reves se pierde la hora del apagon y con ella la
     * posibilidad de ofrecer la parada olvidada. */
    s_vida_previa_off = RELOJ_OFF_DESCONOCIDO;
    s_vida_previa = load_salida_vida(&s_vida_previa_off);

    /* LOS DESFASES EMPIEZAN EN "NO SE SABE", NO EN 0 (27-nov-2026). En BSS valen
     * 0, y 0 es un huso legitimo (UTC): con la copia de desfases perdida, un
     * tramo abierto en CEST y cerrado en CET se corregia +1 h en vez de -1 h y la
     * duracion salia 0. Ahora el punto de partida es "no se sabe", que hace que
     * se use el calculo de antes. */
    s_off_ini = RELOJ_OFF_DESCONOCIDO;
    memset(s_off_ev, RELOJ_OFF_DESCONOCIDO, sizeof(s_off_ev));
    bool offs_del_blob = false;
    salida_offs_blob_t offs_blob;

    size_t len = sizeof(s_st);
    esp_err_t err = load_salida_blob(&s_st, &len);
    /* El tamano de lo GUARDADO, que no es lo mismo que lo leido: nvs_get_blob
     * lo deja en 'len' tanto al ir bien (el del blob) como al devolver
     * INVALID_LENGTH (el real, que no cabia). Se guarda aparte porque 'len' pasa
     * a significar "bytes utiles leidos" cuando se recupera el prefijo. */
    size_t guardado = len;
    /* BLOB MAS LARGO QUE ESTA VERSION (auditoria del 27-oct-2026, hallazgo
     * cab5-core-09): nvs_get_blob() con un buffer mas corto que el blob NO copia
     * nada y devuelve INVALID_LENGTH, asi que se lee entero en un temporal y se
     * copia el prefijo que conocemos (los campos van delante). Antes este caso
     * se descartaba sin decir ni una palabra. */
    if (err == ESP_ERR_NVS_INVALID_LENGTH && guardado > sizeof(s_st) &&
        guardado <= 512) {
        void *tmp = malloc(guardado);
        if (tmp) {
            size_t leido = guardado;
            esp_err_t g = load_salida_blob(tmp, &leido);
            if (g == ESP_OK) {
                memcpy(&s_st, tmp, sizeof(s_st));
                /* ¿VIENEN LOS DESFASES DETRAS DEL ESTADO? (ver salida_offs_blob_t) */
                if (leido >= sizeof(s_st) + sizeof(offs_blob)) {
                    memcpy(&offs_blob, (const uint8_t *)tmp + sizeof(s_st),
                           sizeof(offs_blob));
                    offs_del_blob = (offs_blob.magic == SALIDA_OFFS_MAGIC);
                }
                len = sizeof(s_st);   /* util: el prefijo que conocemos */
                err = ESP_OK;
            }
            free(tmp);
        } else {
            ESP_LOGE(TAG, "sin memoria para leer %u B del estado guardado: se "
                          "descarta", (unsigned)guardado);
        }
    }
    if (err != ESP_OK || len != sizeof(s_st) || s_st.version != SALIDA_BLOB_VERSION) {
        /* SE DICE SIEMPRE QUE PASA (misma auditoria): antes solo se imprimia con
         * err == ESP_OK, o sea con el blob MAS CORTO, que es justo el que se lee
         * bien; con el MAS LARGO o con cualquier error de NVS no salia ni una
         * linea y se perdian en silencio el nombre, la carpeta y los eventos
         * abiertos. Y "no habia nada" no es lo mismo que "no se pudo leer". */
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGI(TAG, "no habia estado guardado: arranco sin salida en curso");
        } else if (err != ESP_OK) {
            ESP_LOGE(TAG, "no he podido leer el estado guardado (%s, %u B): se "
                          "descarta y se pierden los eventos abiertos",
                     esp_err_to_name(err), (unsigned)guardado);
        } else {
            ESP_LOGW(TAG, "estado guardado incompatible (version %u, %u bytes): se descarta",
                     (unsigned)s_st.version, (unsigned)guardado);
        }
        memset(&s_st, 0, sizeof(s_st));
        s_st.version = SALIDA_BLOB_VERSION;
        s_st.tipo    = SALIDA_NINGUNA;
    }

    /* DESFASES: mandan los que vienen dentro del blob. Si el blob es de antes de
     * esta version (o se perdio), se tira de la copia vieja en su clave; y si
     * tampoco esta, se quedan en "no se sabe" y se usa el calculo de antes. */
    if (offs_del_blob) {
        s_off_ini = offs_blob.off_ini;
        memcpy(s_off_ev, offs_blob.off_ev, sizeof(s_off_ev));
    } else {
        int8_t v[1 + SALIDA_EVENTOS_MAX];
        memset(v, RELOJ_OFF_DESCONOCIDO, sizeof(v));
        if (load_salida_offs(v, sizeof(v)) == ESP_OK) {
            s_off_ini = v[0];
            memcpy(s_off_ev, &v[1], sizeof(s_off_ev));
        }
    }

    /* Lo que sale de la NVS no se da por bueno aunque la version y el tamano
     * cuadren. Tres saneos que cuestan tres lineas:
     *  - Los textos, terminados a la fuerza: uno sin terminador se leeria mas
     *    alla de su sitio (aqui mismo se imprimen con %s, y el nombre acaba en
     *    la ruta de la carpeta del viaje en la SD de la P4).
     *  - El tipo, dentro del enum: un valor cualquiera haria creer que hay una
     *    salida en curso que no existe, y salida_hay() solo mira que no sea
     *    NINGUNA.
     *  - El numero de eventos, acotado, o los bucles leerian fuera del array. */
    s_st.nombre[SALIDA_NOMBRE_MAX - 1]   = '\0';
    s_st.carpeta[SALIDA_CARPETA_MAX - 1] = '\0';
    if (s_st.tipo > (uint8_t)SALIDA_PUNTUAL) {
        ESP_LOGW(TAG, "tipo de salida guardado fuera de rango (%u): lo descarto",
                 (unsigned)s_st.tipo);
        s_st.tipo = SALIDA_NINGUNA;
    }
    if (s_st.n_eventos > SALIDA_EVENTOS_MAX) s_st.n_eventos = SALIDA_EVENTOS_MAX;

    refrescar_vista();

    if (s_st.tipo == SALIDA_VIAJE) {
        ESP_LOGI(TAG, "viaje en curso: '%s' (%s), %u evento(s) abierto(s)",
                 s_st.nombre, s_st.carpeta, (unsigned)s_st.n_eventos);
    } else if (s_st.tipo == SALIDA_PUNTUAL) {
        ESP_LOGI(TAG, "salida puntual en curso: '%s' (%s), %s, %u evento(s) abierto(s)",
                 s_st.nombre, s_st.carpeta,
                 s_st.declarado ? "ya declarada" : "esperando llegar",
                 (unsigned)s_st.n_eventos);
    } else {
        ESP_LOGI(TAG, "sin salida en curso");
    }

    if (xTaskCreate(vida_task, "salida_vida", 3072, NULL, 3, NULL) != pdPASS) {
        ESP_LOGE(TAG, "xTaskCreate(vida_task) fallo: sin marca de vida de la salida");
    }
}

const salida_vista_t *salida_get(void)
{
    return &s_vista;
}

/* ── Utilidades de fecha ─────────────────────────────────────────────────── */

/* Tope de cordura. Una parada puede durar semanas, pero no anos: si salen mas
 * de 30 dias es que el RELOJ ha dado un salto entre la apertura y el cierre (la
 * P4 restaura la hora de un respaldo en NVS y el GPS la corrige despues, ver la
 * auditoria del 13-oct-2026). Sin tope, eso se manda como "noches" y la P4
 * multiplica el precio por decenas. Se acota y se avisa. */
#define SALIDA_NOCHES_MAX 30

/* Lo que hay que sumarle al INICIO de un tramo para que la duracion salga bien
 * cuando ha cambiado la hora (B19). Es el reemplazo directo de
 * reloj_delta_horario_desde(): busca el tramo por su hora de inicio y usa el
 * desfase con el que se abrio; si no lo conoce (o el epoch no es de un tramo
 * abierto, como "ahora"), delega en el calculo de antes. */
int salida_delta_epoch(uint32_t epoch_ini)
{
    if (epoch_ini == 0) return 0;
    if (s_st.epoch_ini == epoch_ini)
        return reloj_delta_horario_off(epoch_ini, s_off_ini);
    for (int i = 0; i < s_st.n_eventos; i++)
        if (s_st.eventos[i].epoch_ini == epoch_ini)
            return reloj_delta_horario_off(epoch_ini, s_off_ev[i]);
    return reloj_delta_horario_desde(epoch_ini);
}

uint32_t salida_noches(uint32_t epoch_ini, uint32_t epoch_fin)
{
    /* EL DIA DE CALENDARIO NO SE CORRIGE (A4-N2, auditoria del 07-dic-2026): la
     * hora de pared con la que empezo el tramo es la del epoch crudo, y el dia
     * de inicio tiene que salir de ahi. Aplicarle el salto de horario a la
     * division por 86400 movia el dia: una pernocta que empieza a las 23:30 de
     * la noche del cambio de primavera pasaba a las 00:30 del dia siguiente y
     * contaba 0 noches (el P4 cobraba 1). El salto se usa SOLO para comprobar
     * que la duracion tiene sentido, como antes. */
    uint32_t dia_ini = epoch_ini;
    uint32_t ini_corr = epoch_ini;
    int d = salida_delta_epoch(epoch_ini);
    if (d) ini_corr = (uint32_t)((int32_t)epoch_ini + d);
    if (epoch_fin <= ini_corr) return 0;
    /* Cambios de dia de calendario, no periodos de 24 h: llegas el viernes por
     * la tarde y te vas el sabado por la manana y eso es UNA noche. Los epoch
     * ya vienen desplazados a hora local, asi que el dia es una division. */
    uint32_t n = (epoch_fin / 86400) - (dia_ini / 86400);
    if (n > SALIDA_NOCHES_MAX) {
        ESP_LOGW("salida", "noches fuera de lo creible (%lu): el reloj ha dado un "
                           "salto entre %lu y %lu. Se mandan %d",
                 (unsigned long)n, (unsigned long)dia_ini,
                 (unsigned long)epoch_fin, SALIDA_NOCHES_MAX);
        n = SALIDA_NOCHES_MAX;
    }
    return n;
}

void salida_fecha_compacta(uint32_t epoch_local, char *buf, size_t n)
{
    if (!buf || n < 9) return;
    /* gmtime y no localtime: el epoch YA viene desplazado a la hora local de la
     * P4 (ver mini_proto.h), asi que aplicarle otro huso lo correria otra vez. */
    time_t t = (time_t)epoch_local;
    struct tm tmv;
    gmtime_r(&t, &tmv);

    /* Acotado a proposito: con un epoch corrupto, gmtime_r puede devolver un
     * anio de cinco cifras y la fecha se saldria del buffer. Ademas asi un
     * nombre de carpeta raro se nota (sale "00000101") en vez de reventar. */
    unsigned anio = (unsigned)(tmv.tm_year + 1900);
    unsigned mes  = (unsigned)(tmv.tm_mon + 1);
    unsigned dia  = (unsigned)tmv.tm_mday;
    if (anio > 9999) anio = 0;
    if (mes  > 12)   mes  = 1;
    if (dia  > 31)   dia  = 1;
    snprintf(buf, n, "%04u%02u%02u", anio, mes, dia);
}

bool parada_sitio_es_de_pago(uint8_t sitio)
{
    return sitio == SITIO_PARKING_PAGO ||
           sitio == SITIO_AREA_PAGO    ||
           sitio == SITIO_CAMPING;
}

/* ── Nombre de carpeta ───────────────────────────────────────────────────── */

/* Sanea el nombre tecleado para que valga como nombre de carpeta en la SD.
 *
 * Las vocales acentuadas y la ñ se MAPEAN en vez de tirarse: "Cataluña" tiene
 * que quedar "Cataluna" y no "Cataluа" ni "Catalua". Llegan en UTF-8, o sea en
 * dos bytes que empiezan por 0xC3.
 *
 * Devuelve la longitud escrita. */
static size_t sanear(const char *in, char *out, size_t n)
{
    static const char *const ACENTOS = "aeiouAEIOUnNcCuU";
    /* Segundo byte UTF-8 de: á é í ó ú Á É Í Ó Ú ñ Ñ ç Ç ü Ü */
    static const unsigned char SEGUNDO[] = {
        0xA1,0xA9,0xAD,0xB3,0xBA,0x81,0x89,0x8D,0x93,0x9A,0xB1,0x91,0xA7,0x87,0xBC,0x9C
    };

    size_t u = 0;
    bool ultimo_guion = true;   /* true al principio: evita empezar por '_' */

    for (const unsigned char *p = (const unsigned char *)in; *p && u + 1 < n; p++) {
        char c = 0;

        if (*p == 0xC3 && p[1]) {
            for (size_t i = 0; i < sizeof(SEGUNDO); i++) {
                if (p[1] == SEGUNDO[i]) { c = ACENTOS[i]; break; }
            }
            p++;                       /* consume el segundo byte pase lo que pase */
            if (!c) continue;
        } else if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                   (*p >= '0' && *p <= '9')) {
            c = (char)*p;
        } else if (*p == ' ' || *p == '-' || *p == '_') {
            if (ultimo_guion) continue;         /* no acumular separadores */
            c = '_';
        } else {
            continue;                            /* lo demas, fuera */
        }

        ultimo_guion = (c == '_');
        out[u++] = c;
    }

    while (u > 0 && out[u - 1] == '_') u--;      /* ni terminar en '_' */
    out[u] = 0;
    return u;
}

/* ── Abrir y cerrar la salida ────────────────────────────────────────────── */

bool salida_abrir_viaje(const char *nombre)
{
    /* SI YA HAY UNA SALIDA EN CURSO NO SE ABRE OTRA (27-nov-2026). Antes se hacia
     * memset() del estado y se BORRABAN la salida y sus eventos abiertos sin
     * avisar; el unico freno era el 409 de la P4, que llega despues. */
    if (s_st.tipo != SALIDA_NINGUNA) {
        ESP_LOGW(TAG, "no se abre viaje '%s': ya hay una salida en curso ('%s')",
                 nombre ? nombre : "", s_st.nombre);
        return false;
    }
    uint32_t ahora;
    if (!reloj_ahora(&ahora)) {
        ESP_LOGW(TAG, "no se abre viaje: todavia no hay hora de la P4");
        return false;
    }

    char limpio[SALIDA_NOMBRE_MAX];
    if (sanear(nombre ? nombre : "", limpio, sizeof(limpio)) == 0) {
        ESP_LOGW(TAG, "no se abre viaje: el nombre queda vacio al sanearlo");
        return false;
    }

    char fecha[9];
    salida_fecha_compacta(ahora, fecha, sizeof(fecha));

    memset(&s_st, 0, sizeof(s_st));
    s_st.tipo      = SALIDA_VIAJE;
    s_st.epoch_ini = ahora;
    snprintf(s_st.nombre,  sizeof(s_st.nombre),  "%s", nombre ? nombre : "");
    /* MISMO ORDEN QUE LA P4: "fecha_destino", no "destino_fecha".
     *
     * Este campo solo se usa en logs (nadie lo lee como ruta), pero estaba al
     * reves que la carpeta de verdad -- la P4 la crea como VIAJES_DIR
     * "/<fecha>_<destino>" (ver op_inicio en config_server_viaje.c) --, asi que
     * el dia que alguien lo use como ruta (o compare nombres) miente. Auditoria
     * del 13-oct-2026, hallazgo B1. */
    snprintf(s_st.carpeta, sizeof(s_st.carpeta), "%s_%s", fecha, limpio);

    s_off_ini = reloj_off_quince_actual();   /* B19: con que desfase se abre */
    guardar();
    offs_guardar();
    refrescar_vista();
    ESP_LOGI(TAG, "viaje abierto: '%s' -> carpeta '%s'", s_st.nombre, s_st.carpeta);
    return true;
}

bool salida_abrir_puntual(const char *nombre)
{
    if (s_st.tipo != SALIDA_NINGUNA) {
        ESP_LOGW(TAG, "no se abre salida puntual '%s': ya hay una salida en curso ('%s')",
                 nombre ? nombre : "", s_st.nombre);
        return false;
    }
    uint32_t ahora;
    if (!reloj_ahora(&ahora)) {
        ESP_LOGW(TAG, "no se abre salida puntual: todavia no hay hora de la P4");
        return false;
    }

    char limpio[SALIDA_NOMBRE_MAX];
    if (sanear(nombre ? nombre : "", limpio, sizeof(limpio)) == 0) {
        ESP_LOGW(TAG, "no se abre salida puntual: el nombre queda vacio al sanearlo");
        return false;
    }

    char fecha[9];
    salida_fecha_compacta(ahora, fecha, sizeof(fecha));

    memset(&s_st, 0, sizeof(s_st));
    s_st.tipo      = SALIDA_PUNTUAL;
    s_st.epoch_ini = ahora;
    snprintf(s_st.nombre,  sizeof(s_st.nombre),  "%s", nombre ? nombre : "");
    /* MISMO ORDEN QUE LA P4: "fecha_destino", no "destino_fecha".
     *
     * Este campo solo se usa en logs (nadie lo lee como ruta), pero estaba al
     * reves que la carpeta de verdad -- la P4 la crea como VIAJES_DIR
     * "/<fecha>_<destino>" (ver op_inicio en config_server_viaje.c) --, asi que
     * el dia que alguien lo use como ruta (o compare nombres) miente. Auditoria
     * del 13-oct-2026, hallazgo B1. */
    snprintf(s_st.carpeta, sizeof(s_st.carpeta), "%s_%s", fecha, limpio);

    s_off_ini = reloj_off_quince_actual();   /* B19: con que desfase se abre */
    guardar();
    offs_guardar();
    refrescar_vista();
    ESP_LOGI(TAG, "salida puntual abierta: '%s' -> carpeta '%s'", s_st.nombre, s_st.carpeta);
    return true;
}

void salida_puntual_marcar_declarada(void)
{
    s_st.declarado = 1;
    guardar();
    refrescar_vista();
    ESP_LOGI(TAG, "salida puntual declarada: '%s'", s_st.nombre);
}

void salida_puntual_desmarcar_declarada(void)
{
    s_st.declarado = 0;
    guardar();
    refrescar_vista();
    ESP_LOGI(TAG, "salida puntual desdeclarada (deshacer): '%s'", s_st.nombre);
}

void salida_cerrar(void)
{
    if (s_st.n_eventos > 0) {
        /* Quien llama deberia haberlos despachado. Si llegamos aqui con algo
         * abierto es un fallo de la pantalla, no del usuario: que se vea. */
        ESP_LOGE(TAG, "se cierra la salida con %u evento(s) abierto(s): se pierden",
                 (unsigned)s_st.n_eventos);
    }
    memset(&s_st, 0, sizeof(s_st));
    s_st.tipo    = SALIDA_NINGUNA;
    /* guardar() y no clear_salida_blob(): la version anterior ignoraba el
     * resultado del borrado -- si fallaba (NVS con problemas justo en ese
     * instante), la salida quedaba cerrada en memoria pero seguia abierta
     * de verdad en el disco, y "resucitaba" al siguiente arranque
     * (salida_init() carga lo que haya en NVS, no lo que se creyo cerrado).
     * guardar() escribe este mismo estado (ya a SALIDA_NINGUNA) por el
     * camino normal, que ya avisa por su cuenta si el commit falla.
     * Detectado el 09-sep-2026. */
    guardar();
    refrescar_vista();
    ESP_LOGI(TAG, "salida cerrada");
}

/* ── Eventos ─────────────────────────────────────────────────────────────── */

uint32_t salida_evento_abrir(evento_tipo_t tipo, uint8_t sub, uint8_t sub2)
{
    if (s_st.tipo == SALIDA_NINGUNA) {
        ESP_LOGW(TAG, "no se abre evento %d: no hay salida en curso", (int)tipo);
        return 0;
    }
    if (s_st.n_eventos >= SALIDA_EVENTOS_MAX) {
        ESP_LOGW(TAG, "no caben mas eventos abiertos (%d)", SALIDA_EVENTOS_MAX);
        return 0;
    }
    uint32_t ahora;
    if (!reloj_ahora(&ahora)) {
        ESP_LOGW(TAG, "no se abre evento %d: todavia no hay hora de la P4", (int)tipo);
        return 0;
    }

    /* El id se reserva AL ABRIR y no al mandar: asi el apunte lleva el mismo
     * numero aunque se reintente, que es de lo que se agarra la P4 para
     * descartar duplicados. */
    uint32_t id = next_trip_seq();

    s_off_ev[s_st.n_eventos] = reloj_off_quince_actual();   /* B19 */
    salida_evento_t *e = &s_st.eventos[s_st.n_eventos++];
    e->tipo      = (uint8_t)tipo;
    e->sub       = sub;
    e->sub2      = sub2;
    e->contado   = 0;
    e->epoch_ini = ahora;
    e->id        = id;

    guardar();
    offs_guardar();
    refrescar_vista();
    ESP_LOGI(TAG, "evento abierto: tipo=%d sub=%u sub2=%u id=%lu (%u abiertos)",
             (int)tipo, (unsigned)sub, (unsigned)sub2,
             (unsigned long)id, (unsigned)s_st.n_eventos);
    return id;
}

bool salida_evento_borrar(int idx)
{
    if (idx < 0 || idx >= (int)s_st.n_eventos) return false;
    for (int i = idx; i + 1 < (int)s_st.n_eventos; i++) {
        s_st.eventos[i] = s_st.eventos[i + 1];
    }
    for (int i = idx; i + 1 < (int)s_st.n_eventos; i++) {
        s_off_ev[i] = s_off_ev[i + 1];
    }
    s_off_ev[s_st.n_eventos - 1] = RELOJ_OFF_DESCONOCIDO;
    s_st.n_eventos--;
    memset(&s_st.eventos[s_st.n_eventos], 0, sizeof(salida_evento_t));
    /* TAMBIEN LOS DESFASES (auditoria del 25-nov-2026, H-46). Se mueven los
     * indices de s_off_ev[] y hay que grabarlos: si no, tras un apagon la NVS
     * conserva la lista vieja y salida_delta_epoch() casa un tramo con el indice
     * NUEVO y le aplica el desfase de otro (minutos y noches 1 h largos). El
     * propio offs_guardar() dice que se llama "al abrir y al borrar un tramo". */
    offs_guardar();
    guardar();
    refrescar_vista();
    ESP_LOGI(TAG, "evento %d borrado a mano (%u abiertos)", idx, (unsigned)s_st.n_eventos);
    return true;
}

const salida_evento_t *salida_evento_en(int idx)
{
    if (idx < 0 || idx >= (int)s_st.n_eventos) return NULL;
    return &s_st.eventos[idx];
}

int salida_eventos_abiertos(void)
{
    return s_st.n_eventos;
}

const salida_evento_t *salida_evento_primero(void)
{
    return s_st.n_eventos > 0 ? &s_st.eventos[0] : NULL;
}

bool salida_evento_set_inicio(int idx, uint32_t epoch_local)
{
    if (idx < 0 || idx >= s_st.n_eventos) return false;
    /* A4-02 (auditoria del 07-dic-2026): esta funcion existe para la parada que
     * se anota a posteriori, y el epoch que llega (la marca de vida) esta en la
     * escala de ANTES del cambio de hora. El evento se abrio ahora, asi que su
     * s_off_ev[] es el desfase ACTUAL y salida_delta_epoch() devolveria 0: la
     * duracion salia 1 h larga en primavera y 1 h corta en otono, justo al
     * reves de lo que habia dicho el cartel. Se hereda el desfase con el que se
     * tomo la marca; la hora de pared no se toca (hora_corta() ya aplica el
     * delta, y las noches se cuentan con el inicio crudo, ver A4-N2). */
    if (s_vida_previa != 0 && epoch_local == s_vida_previa &&
        s_vida_previa_off != RELOJ_OFF_DESCONOCIDO) {
        s_off_ev[idx] = s_vida_previa_off;
        offs_guardar();
    }
    s_st.eventos[idx].epoch_ini = epoch_local;
    guardar();
    refrescar_vista();
    return true;
}

bool salida_evento_marcar_contado(int idx)
{
    if (idx < 0 || idx >= (int)s_st.n_eventos) return false;
    if (s_st.eventos[idx].contado) return true;   /* ya estaba, nada que hacer */
    s_st.eventos[idx].contado = 1;
    guardar();
    return true;
}

/* ── La parada olvidada ──────────────────────────────────────────────────── */

bool salida_olvido_pendiente(uint32_t *segundos_out, uint32_t *epoch_apagado_out)
{
    if (s_olvido_ya_contestado)        return false;
    if (s_st.tipo != SALIDA_VIAJE)     return false;   /* solo tiene sentido en viaje */
    if (s_st.n_eventos > 0)            return false;   /* ya dejo algo abierto */
    if (s_vida_previa == 0)            return false;   /* nunca hubo marca */

    uint32_t ahora;
    if (!reloj_ahora(&ahora))          return false;

    /* A2-03 (auditoria del 29-nov-2026): la marca quedo en la escala horaria de
     * cuando se tomo. Si el huso cambio mientras la pantalla estaba apagada, la
     * resta en bruto miente (en PRIMAVERA el hueco sale 1 h LARGO; en otono la
     * guarda de "reloj hacia atras" tapaba el caso por casualidad). Con el
     * desfase de la marca se corrige a tiempo real. Sin desfase (marca de un
     * firmware anterior), la resta en bruto de siempre. */
    uint32_t marca = s_vida_previa;
    if (s_vida_previa_off != RELOJ_OFF_DESCONOCIDO) {
        int d = reloj_delta_horario_off(s_vida_previa, s_vida_previa_off);
        if (d) marca = (uint32_t)((int32_t)s_vida_previa + d);
    }
    if (ahora <= marca)                return false;   /* reloj hacia atras: no inventar */

    uint32_t hueco = ahora - marca;
    if (hueco < SALIDA_OLVIDO_MIN_S)   return false;

    if (segundos_out)      *segundos_out      = hueco;
    /* SE DEVUELVE LA MARCA CRUDA, NO LA CORREGIDA (A4-02, auditoria del
     * 07-dic-2026). Es la hora de pared a la que se fue la luz y es la que
     * enseña el cartel y con la que se cuentan las noches; el desfase con el que
     * se tomo viaja aparte y lo apunta salida_evento_set_inicio() al abrir el
     * tramo, que es donde se corrige la duracion. Si se devolviera la marca ya
     * desplazada, una pernocta que empieza a las 23:30 contaria 0 noches. */
    if (epoch_apagado_out) *epoch_apagado_out = s_vida_previa;
    return true;
}

void salida_olvido_descartar(void)
{
    s_olvido_ya_contestado = true;
}
