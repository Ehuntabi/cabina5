/* udp_rx.c - Receiver UDP del satelite (la cabina), asociado al SoftAP de la P4 como STA.
 *
 * Portado del satelite viejo C6 (victron_mini/main/net/udp_rx.c, retirado el
 * 17-sep-2026): mismo protocolo, mismo patron de reconexion.
 *
 * SSID/password NO estan hardcodeados en firmware: se guardan en NVS
 * (config_storage.c, load/save_wifi_config) para poder cambiar de P4 (ej.
 * la de repuesto para pruebas) desde la pantalla de Ajustes sin
 * reflashear. wifi_credentials.h (no versionado) solo se usa como valor
 * de fabrica la PRIMERA vez que arranca con NVS vacia -- el mismo
 * problema que ya sufrio victron_mini (password fija en firmware, sin
 * forma de cambiarla sin reflashear) queda resuelto aqui.
 *
 * Flujo:
 *  1. nvs/netif/event_loop init.
 *  2. Carga SSID/pass de NVS (o de wifi_credentials.h si es la primera vez).
 *  3. esp_wifi en modo STA, conecta al AP de la P4.
 *  4. Reconexion automatica si la pierde.
 *  5. Tras obtener IP por DHCP, arranca task que bind UDP en :4242 y
 *     llama data_model_update_from_msg con cada mini_msg_t valido.
 */
#include "udp_rx.h"
#include "udp_nav.h"
#include "mini_proto.h"
#include "wifi_credentials.h"
#include "config_storage.h"
#include "../data_model.h"
#include "../reloj.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_crc.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "lwip/sockets.h"
#include <string.h>
#include <errno.h>
#include <sys/time.h>   /* struct timeval: la espera del socket (SO_RCVTIMEO) */

static const char *TAG = "udp_rx";

/* BIT0 estaba reservado a "asociada" y nadie lo esperaba nunca: se pone y se
 * borra, y el unico xEventGroupWaitBits del fichero espera GOT_IP. Se quito en
 * la auditoria del 25-nov-2026 (H-43). */
#define WIFI_BIT_GOT_IP     BIT1

static EventGroupHandle_t s_wifi_events;
static uint32_t s_msgs_ok = 0;
static uint32_t s_msgs_bad = 0;
/* A6-04 (auditoria del 29-nov-2026): versiones vistas, para el aviso de
 * firmware mezclado en la pantalla de Ajustes. Ambas viven solo en la tarea de
 * recepcion (lecturas de la UI por la funcion getter: uint8, atomico en el
 * ESP32). */
static uint8_t s_p4_ver = 0;          /* version de la ultima trama buena */
static uint8_t s_ver_descartada = 0;  /* ultima version rechazada (0 = ninguna) */

uint8_t udp_rx_version_descartada(void)
{
    return s_ver_descartada;
}


/* Estado del enlace, para la pantalla de informacion (view_info.c): con esto se
 * distingue "no veo la red" de "estoy asociada pero la P4 no manda nada" de
 * "todo bien". Sin esto, en la furgo solo se veia el punto gris y habia que
 * adivinar por que. 30-sep-2026. */
static _Atomic bool s_asociado = false;

/* Cuando llego el ultimo mensaje valido (esp_timer, microsegundos). Lo escribe
 * rx_task y lo LEE LA TAREA DE DIBUJO (udp_rx_enlace, para el "llevo N s sin
 * datos" de la pantalla de informacion), asi que cruza tareas -- y es un dato de
 * 64 bits: en este CPU, de 32, se lee y se escribe en DOS accesos, de modo que
 * sin cerrojo una lectura puede llevarse la mitad de un valor y la mitad del
 * otro y salir un "sin datos" absurdo (lectura rasgada). Mismo motivo y mismo
 * patron que data_model.c y reloj.c. Auditoria del 16-oct-2026. */
static portMUX_TYPE s_mux_ultimo = portMUX_INITIALIZER_UNLOCKED;
static int64_t s_ultimo_rx_us = 0;   /* protegido por s_mux_ultimo */

static void ultimo_rx_marcar(void)
{
    portENTER_CRITICAL(&s_mux_ultimo);
    s_ultimo_rx_us = esp_timer_get_time();
    portEXIT_CRITICAL(&s_mux_ultimo);
}

static int64_t ultimo_rx_leer(void)
{
    portENTER_CRITICAL(&s_mux_ultimo);
    int64_t t = s_ultimo_rx_us;
    portEXIT_CRITICAL(&s_mux_ultimo);
    return t;
}

/* LOS TRES CAMPOS DEL DESCARTE VAN JUNTOS (tanda 2 de la auditoria del
 * 18-oct-2026): los escribe la tarea de recepcion y los lee la de dibujo, y
 * "volatile" no hace atomico un grupo: la pantalla podia enseñar el motivo de
 * un paquete con la version o el tamaño de otro. Se copian en bloque bajo el
 * mismo cerrojo. */
/* Senal medida por ESTA tarea, no por la de dibujo: preguntarle al Wi-Fi desde
 * la tarea de LVGL puede bloquearla (la API coge su cerrojo) y con el vigilante
 * de tareas encima eso es un reinicio. Paso el 30-sep-2026: la pantalla de
 * Configuracion reiniciaba la placa por preguntar cada segundo. */
static volatile int     s_rssi_cache = 0;
static volatile int64_t s_rssi_us = 0;
static esp_timer_handle_t s_reconnect_timer;
static esp_timer_handle_t s_dhcp_timer;      /* asociada sin IP: ver dhcp_timer_cb */
static int                s_dhcp_fallos;     /* intentos seguidos de IP fija (ver dhcp_timer_cb) */
#define RECONNECT_DELAY_US (500 * 1000)

/* ── Vigilante de DATOS (2-oct-2026) ────────────────────────────────────────
 *
 * Para que sirve: la cabina puede quedar ASOCIADA y MUDA. Paso el 2-oct-2026 en
 * el banco, con la P4 recien arrancada: la radio aceptaba la asociacion (eso lo
 * hace el C6 por su cuenta) pero NINGUN paquete cruzaba en ningun sentido, asi
 * que ni llegaba la telemetria ni el DHCP contestaba. La pantalla se quedaba en
 * "sin datos" y no habia forma de salir de ahi sin tocar nada.
 *
 * Con esto: si estamos asociados y llevamos SIN_DATOS_US sin recibir un mensaje
 * valido, se fuerza una reconexion (desconectar y volver a conectar). El
 * reconectar rehace la asociacion desde cero y, con ella, el camino de datos.
 * Los primeros intentos van seguidos; si no hay manera, se espacian mucho para
 * no estar tirando el enlace cada poco.
 *
 * LOS NUMEROS ESTAN ELEGIDOS CON CUIDADO (2-oct-2026, corregidos el mismo dia):
 * al principio eran 15 s y el resultado fue PEOR, no mejor. La razon es que hay
 * un fallo que la cabina NO puede arreglar desde su lado: cuando la P4 arranca
 * con el camino de datos del AP muerto (asociacion si, paquetes no), por mucho
 * que la cabina se reconecte sigue muda; lo unico que la cura es que la P4
 * reinicie su AP, y eso su escalera lo hace en unos 4 minutos. Si la cabina se
 * pone a desconectar cada 15 s, lo unico que consigue es que la pantalla parpadee
 * ("sin conexion") y que el DHCP no llegue a cuajar. Por eso: 60 s de silencio
 * para el primer intento (le da tiempo a la P4), y despues uno cada 5 minutos
 * como mucho. La paciencia es aqui la virtud.
 *
 * OJO: la medida la hace la tarea de recepcion (recvfrom con espera de 2 s), no
 * la de dibujo: preguntarle al Wi-Fi desde LVGL bloquea la UI y con el watchdog
 * de tareas encima eso es un reinicio. Ya paso el 30-sep-2026. */
#define SIN_DATOS_US          (60 * 1000 * 1000)      /* 1er intento: 1 min */
#define SIN_DATOS_US_LARGO    (5 * 60 * 1000 * 1000)  /* despues: cada 5 min */
#define SIN_DATOS_TOLERANCIA  2

static int      s_sin_datos_intentos = 0;
static int64_t  s_ultimo_intento_us  = 0;   /* ultima reconexion forzada */
static int64_t  s_escucha_desde_us   = 0;   /* cuando se abrio el socket */
static bool     s_aviso_mudez_dado   = false;
/* Cierto mientras la IP la pusimos nosotros (el DHCP no contesto). Se usa para
 * volver a intentar el DHCP en la siguiente reconexion: si no, la cabina se
 * queda con la IP fija para siempre y la P4 (que mira sus concesiones) cree que
 * el enlace esta roto aunque funcione. */
static _Atomic bool s_ip_fija = false;

static char s_ssid[33];
static char s_pass[65];

/* ── CERROJO DE LAS CREDENCIALES (17-oct-2026) ──────────────────────────────
 *
 * s_ssid/s_pass los ESCRIBE la tarea de la UI al guardar en Ajustes y los LEE
 * wifi_aplicar_task al aplicarlos (y el log, y la pantalla). Un strncpy de 65
 * bytes no es atomico: sin cerrojo, la tarea que aplica puede coger el SSID de
 * una version y la clave de otra (o media clave), empujar al driver una
 * configuracion que no existe y acabar en el camino lento de rearmar la radio.
 * La ventana es toda la aplicacion, que el propio fichero documenta que puede
 * tardar minutos.
 *
 * Se arregla con un mutex y una regla: NADIE lee s_ssid/s_pass directamente,
 * siempre por creds_copiar() (que devuelve una copia coherente). Se crea en
 * udp_rx_start, antes de la primera lectura concurrente; hasta entonces el
 * acceso es de una sola tarea y las macros no hacen nada.
 */
static SemaphoreHandle_t s_cred_mtx = NULL;

/* ── LOS DOS NOMBRES DEL AP DE LA P4 (01-nov-2026) ─────────────────────────
 *
 * La P4 se llamaba "VictronConfig" y pasa a llamarse "P4Config" (el proyecto ya
 * no se llama victron: eso es una parte de lo que lleva dentro). El nombre de
 * fabrica lo cambia la P4, pero las cabinas se quedan con el suyo guardado en
 * NVS y la app con el suyo apuntado: si la P4 se renombra y la cabina solo
 * prueba un nombre, la cabina se queda SIN P4 -- ni telemetria, ni apuntes de
 * viaje, ni OTA para arreglarlo. Y hay dos instaladas en la autocaravana.
 *
 * Asi que se prueban los dos, pero SOLO CON PRUEBAS: cuando el driver dice
 * NO_AP_FOUND (la red no esta con ese nombre) ya se hace un escaneo para el log
 * -- ver log_redes_visibles --, y si en ESE escaneo aparece el otro nombre se
 * cambia a el y se reconecta. Nada de cambiar a ciegas cada pocos segundos: una
 * cabina fuera de cobertura no puede llenar la tarjeta de lineas ni ponerse a
 * buscar un nombre que no existe.
 *
 * El cambio de nombre se hace en RAM y, cuando CONSIGUE IP, se apunta en NVS
 * (s_ssid_guardar): asi el proximo arranque entra a la primera en vez de volver
 * a descubrirlo. Solo se guarda lo que ha funcionado. Si el SSID guardado no es
 * ninguno de los dos nombres, no se toca nada.
 *
 * Un guardado del usuario en Ajustes manda siempre: wifi_pedir_otro_nombre()
 * comprueba bajo el cerrojo que s_ssid sigue siendo el que se vio en el escaneo,
 * y udp_rx_set_credentials() limpia el "pendiente" para que no se le pise.
 *
 * Se quita cuando las tres placas y la app esten actualizadas y la P4 ya
 * anuncie el nombre nuevo desde hace tiempo. */
#define WIFI_SSID_HOY              "VictronConfig"
#define WIFI_SSID_NUEVO            "P4Config"

#define CREDS_LOCK()   do { if (s_cred_mtx) (void)xSemaphoreTake(s_cred_mtx, portMAX_DELAY); } while (0)
#define CREDS_UNLOCK() do { if (s_cred_mtx) xSemaphoreGive(s_cred_mtx); } while (0)

/* Copia coherente de las credenciales para quien las vaya a leer. */
static void creds_copiar(char *ssid, size_t n_ssid, char *pass, size_t n_pass)
{
    CREDS_LOCK();
    if (ssid && n_ssid) { strncpy(ssid, s_ssid, n_ssid - 1); ssid[n_ssid - 1] = '\0'; }
    if (pass && n_pass) { strncpy(pass, s_pass, n_pass - 1); pass[n_pass - 1] = '\0'; }
    CREDS_UNLOCK();
}

/* Y el unico sitio que las escribe (desde aqui, siempre bajo el cerrojo). */
static void creds_guardar(const char *ssid, const char *pass)
{
    CREDS_LOCK();
    strncpy(s_ssid, ssid, sizeof(s_ssid) - 1); s_ssid[sizeof(s_ssid) - 1] = '\0';
    strncpy(s_pass, pass, sizeof(s_pass) - 1); s_pass[sizeof(s_pass) - 1] = '\0';
    CREDS_UNLOCK();
}

static void load_or_init_credentials(void)
{
    size_t ssid_len = sizeof(s_ssid);
    size_t pass_len = sizeof(s_pass);
    esp_err_t err = load_wifi_config(s_ssid, &ssid_len, s_pass, &pass_len);
    /* Un SSID VACIO es "sin configurar", no una configuracion valida (16-oct-2026):
     * con el, el driver no se asocia a nada y la pantalla se queda SIN P4 para
     * siempre -- y el fallback de abajo no saltaba, porque la lectura si
     * "funcionaba" (devolvia ESP_OK con la cadena vacia). Se podia llegar ahi
     * borrando el campo SSID en Ajustes: se guardaba, la UI decia "Guardado,
     * reconectando...", y luego "P4: sin red (busco )". Se trata como si no
     * hubiera nada guardado y se vuelve al valor de fabrica.
     *
     * Y UNA CLAVE VACIA TAMPOCO (auditoria del 27-oct-2026, hallazgo
     * cab5-core-02): con WPA2 no hay asociacion posible sin clave, asi que es
     * el mismo caso -- y el fallback solo miraba el SSID, de modo que una clave
     * borrada en Ajustes por un firmware viejo dejaba la pantalla sin P4 hasta
     * que alguien la volviera a teclear. */
    if (err == ESP_OK && (s_ssid[0] == '\0' || s_pass[0] == '\0')) {
        ESP_LOGW(TAG, "credenciales incompletas en NVS (ssid=%u B, clave=%u B): "
                      "las trato como 'sin configurar'",
                 (unsigned)strlen(s_ssid), (unsigned)strlen(s_pass));
        err = ESP_ERR_NOT_FOUND;
    }
    if (err != ESP_OK) {
        ESP_LOGI(TAG, "Sin credenciales en NVS, usando valor de fabrica de wifi_credentials.h");
        strncpy(s_ssid, WIFI_CRED_SSID, sizeof(s_ssid) - 1);
        s_ssid[sizeof(s_ssid) - 1] = '\0';
        strncpy(s_pass, WIFI_CRED_PASS, sizeof(s_pass) - 1);
        s_pass[sizeof(s_pass) - 1] = '\0';
        save_wifi_config(s_ssid, s_pass);
    }
}

/* Ver WIFI_SSID_HOY: los dos nombres del AP de la P4. */
static const char *wifi_otro_nombre(const char *ssid);
static void wifi_pedir_otro_nombre(const char *observado);

/* Lista las redes que ve la radio. Solo para diagnostico: cuando la P4 no
 * aparece, esto dice si el problema es que no esta emitiendo, que se llama de
 * otra forma o que su cifrado no pasa el filtro de wifi_configure_sta(). */
/* Backoff tras fallos seguidos: 60s al principio, hasta 5 min si la red
 * lleva un buen rato sin aparecer. Es solo diagnostico (confirmado con el
 * usuario el 09-sep-2026) -- el listado en si no cambia, pero cada escaneo
 * bloquea ~2s, y en una reconexion larga (fuera de cobertura varias horas) el
 * minuto fijo lo dispara cientos de veces sin aportar nada nuevo al log.
 *
 * OJO, CAMBIADO EL 01-nov-2026: esto se llamaba desde on_wifi_event, que corre
 * en la TAREA DE EVENTOS DEL SISTEMA; un esp_wifi_scan_start(..., true) ahi
 * bloquea ~2 s y retrasa TODOS los eventos de Wi-Fi e IP de la placa. Ademas,
 * como de este escaneo ahora depende el cambio de nombre del AP (ver
 * WIFI_SSID_HOY), un fallo del driver (ESP_ERR_WIFI_STATE) dejaba a la cabina
 * sin probar el otro nombre. Ahora la desconexion solo PIDE el escaneo
 * (s_escaneo_pedido) y lo hace wifi_aplicar_task, que es una tarea normal. */
#define REDES_BACKOFF_MIN_S   60
#define REDES_BACKOFF_MAX_S  300
#define REDES_BACKOFF_TRAS_N_FALLOS  5   /* fallos seguidos antes de espaciar al maximo */
/* Fuera de la funcion (no 'static' local) para que on_wifi_event pueda
 * ponerlo a 0 en WIFI_EVENT_STA_CONNECTED: sin resetearlo, una desconexion
 * NUEVA (dias despues, red distinta) heredaba el backoff largo de una
 * caida anterior ya resuelta, en vez de volver a diagnosticar rapido desde
 * el principio. */
static int s_redes_fallos_seguidos = 0;
static void log_redes_visibles(void)
{
    static int64_t ultimo_us = 0;
    int64_t intervalo_s = (s_redes_fallos_seguidos >= REDES_BACKOFF_TRAS_N_FALLOS)
                        ? REDES_BACKOFF_MAX_S : REDES_BACKOFF_MIN_S;
    int64_t ahora = esp_timer_get_time();
    if (ultimo_us != 0 && (ahora - ultimo_us) < intervalo_s * 1000000LL) return;
    ultimo_us = ahora;
    s_redes_fallos_seguidos++;

    wifi_scan_config_t cfg = { .show_hidden = true };
    if (esp_wifi_scan_start(&cfg, true) != ESP_OK) return;

    uint16_t n = 0;
    esp_wifi_scan_get_ap_num(&n);
    if (n == 0) {
        ESP_LOGW(TAG, "Escaneo: NO se ve ninguna red. La P4 no esta emitiendo "
                      "o esta fuera de alcance.");
        return;
    }
    if (n > 12) n = 12;

    wifi_ap_record_t *aps = calloc(n, sizeof(*aps));
    if (!aps) return;
    if (esp_wifi_scan_get_ap_records(&n, aps) == ESP_OK) {
        char ssid_ahora[sizeof(s_ssid)];
        creds_copiar(ssid_ahora, sizeof(ssid_ahora), NULL, 0);
        ESP_LOGW(TAG, "Escaneo: %u redes visibles (busco '%s')", n, ssid_ahora);
        /* ¿ESTA LA P4 CON EL OTRO NOMBRE? Ver WIFI_SSID_HOY: si el guardado no
         * aparece pero el otro si, es que la han renombrado y hay que seguirlo. */
        const char *otro = wifi_otro_nombre(ssid_ahora);
        bool vi_esta = false, vi_el_otro = false;
        for (uint16_t i = 0; i < n; i++) {
            const bool es_esta = strcmp((const char *)aps[i].ssid, ssid_ahora) == 0;
            const bool es_otro = otro && strcmp((const char *)aps[i].ssid, otro) == 0;
            if (es_esta) vi_esta = true;
            if (es_otro) vi_el_otro = true;
            ESP_LOGW(TAG, "  '%s'  canal=%d  rssi=%d  authmode=%d%s%s",
                     (const char *)aps[i].ssid, aps[i].primary, aps[i].rssi,
                     aps[i].authmode,
                     es_esta ? "   <-- ES ESTA" : "",
                     es_otro ? "   <-- ES LA P4 CON EL OTRO NOMBRE" : "");
        }
        /* SOLO se cambia si el nombre guardado NO esta a la vista (si esta y no
         * entra, el problema es la clave, no el nombre) y el otro SI. Antes
         * bastaba con ver el otro: con los dos nombres en el aire -- dos placas,
         * un vecino, o la transicion -- la cabina se ponia a saltar de uno a
         * otro cada escaneo. Revision independiente del 01-nov-2026. */
        if (!vi_esta && vi_el_otro) wifi_pedir_otro_nombre(ssid_ahora);
    }
    free(aps);
}

static esp_err_t wifi_configure_sta(void)
{
    /* COPIA LOCAL, no los globales (ver el cerrojo de arriba): asi lo que se
     * empuja al driver es UNA configuracion coherente aunque la UI guarde otra
     * cosa a la mitad. */
    char ssid[sizeof(s_ssid)], pass[sizeof(s_pass)];
    creds_copiar(ssid, sizeof(ssid), pass, sizeof(pass));

    wifi_config_t wc = {0};
    /* Copia a mano y con el cero GARANTIZADO (migracion a IDF 5.5.5,
     * 7-oct-2026). Aqui estaban dos strncpy, que dejan la cadena sin terminar si
     * el origen mide justo lo que el campo (SSID de 32 = el maximo permitido), y
     * el GCC 14 que trae el 5.5 lo detecta y corta el build. Con snprintf tampoco
     * vale: si puede truncar, avisa igual. Y el aviso era correcto -- sin el cero
     * el driver de Wi-Fi leia lo que hubiera detras del campo. */
    memcpy(wc.sta.ssid, ssid, sizeof(wc.sta.ssid));
    wc.sta.ssid[sizeof(wc.sta.ssid) - 1] = '\0';
    memcpy(wc.sta.password, pass, sizeof(wc.sta.password));
    wc.sta.password[sizeof(wc.sta.password) - 1] = '\0';
    /* Si la red o la clave venian mas largas que el campo, se han recortado: que
     * quede en el log, porque el sintoma si no es un "NO_AP_FOUND" que despista. */
    if (strlen(ssid) >= sizeof(wc.sta.ssid) ||
        strlen(pass) >= sizeof(wc.sta.password)) {
        ESP_LOGW(TAG, "SSID/clave mas largos que el campo del driver: recortados");
    }
    /* 'threshold' es el cifrado MINIMO que se acepta y va por el valor del enum,
     * asi que poner uno mas alto que el del AP hace que el escaneo lo descarte y
     * el sintoma sea un enganoso "reason=201 (NO_AP_FOUND)": parece que la red
     * no esta, cuando esta delante.
     *
     * Historia, porque costo una noche entera (21-ago-2026): el AP del 7" estuvo
     * ABIERTO y llamandose "ESP_<MAC>" desde julio -- el C6 llevaba el firmware
     * de fabrica de la placa, hablaba otro protocolo, la configuracion del AP le
     * llegaba vacia y levantaba el suyo por defecto. Se arreglo actualizando el
     * firmware del C6 desde el propio 7" (Ajustes -> Wi-Fi -> Actualizar radio),
     * y desde entonces el AP es "VictronConfig" (hoy "P4Config") con WPA2 de
     * verdad. Ver WIFI_SSID_HOY: aqui se aceptan los dos nombres.
     *
     * Por eso esto vuelve a WPA2_PSK: acepta el AP y rechaza redes abiertas o
     * WEP, que es de lo que protege. Si alguna vez reaparece el AP abierto, el
     * problema esta en el C6, NO aqui: no bajar esto sin mirar antes el log del
     * 7" ("AP en la radio: ssid=... authmode=..."). */
    wc.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    wc.sta.pmf_cfg.required = false;
    /* EL RETORNO SE MIRA (16-oct-2026): es lo unico que dice si el driver ha
     * aceptado la configuracion nueva. Antes se tiraba, y con la radio a medio
     * asociar el cambio se quedaba sin aplicar en silencio: la pantalla decia
     * "Guardado, reconectando..." y seguia en la red vieja hasta el proximo
     * arranque (que es lo que reporto el usuario: "un cambio guardado en ajustes
     * wifi implica un reinicio para que se aplique"). */
    esp_err_t e = esp_wifi_set_config(WIFI_IF_STA, &wc);
    if (e != ESP_OK)
        ESP_LOGW(TAG, "esp_wifi_set_config no acepta el cambio ahora mismo: %s",
                 esp_err_to_name(e));
    ESP_LOGI(TAG, "AP SSID='%s'", ssid);
    return e;
}

void udp_rx_get_credentials(char *ssid_out, size_t ssid_len, char *pass_out, size_t pass_len)
{
    creds_copiar(ssid_out, ssid_len, pass_out, pass_len);
}

/* ── Aplicar el cambio de red SIN bloquear a quien lo pide ─────────────────
 *
 * POR QUE UNA TAREA APARTE (16-oct-2026, medido en el banco). El guardado desde
 * Ajustes llamaba al driver (desconectar, configurar, conectar y, si el driver
 * rechaza el cambio, rearmar la radio con esp_wifi_stop/start) DESDE LA TAREA DE
 * LVGL, que es la que dibuja y la que escribe el log. Son llamadas que pueden
 * bloquear, y lo que se vio fue la pantalla de la 3,5" MUDA -- ni un byte por el
 * puerto serie -- durante minutos justo despues de guardar una clave
 * equivocada. Sin panic y sin coredump: un bloqueo, no un crash.
 *
 * La peticion se deja marcada (s_aplicar_pendiente) y se avisa a la tarea; la
 * tarea se crea UNA vez, en udp_rx_start. Si llega otra peticion mientras se
 * aplica, se coge al terminar (la marca se limpia ANTES de aplicar y los
 * valores buenos son los de s_ssid/s_pass, ya actualizados por quien pidio).
 *
 * El orden de la secuencia es el canonico de IDF y esta comentado alli abajo:
 * es lo que hace que un cambio guardado se aplique SIN reiniciar. */
static TaskHandle_t s_aplicar_task = NULL;
static volatile bool s_aplicar_pendiente = false;
/* Ver el comentario del backoff: el escaneo se pide desde el manejador de
 * eventos y lo hace esta tarea, que puede bloquearse ~2 s sin llevarse por
 * delante todos los eventos de Wi-Fi e IP de la placa. */
static volatile bool s_escaneo_pedido = false;
/* Cierto mientras wifi_aplicar_task tiene un escaneo en marcha. Lo miran el
 * temporizador de reconexion y el manejador de la desconexion: ESCANEAR Y
 * CONECTAR A LA VEZ ABORTA EL ESCANEO (ESP_ERR_WIFI_STATE, ver esp_wifi.h), y un
 * segundo "desconectado" mientras se escanea volvia a armar el temporizador de
 * 0,5 s, que abortaba el escaneo y se perdia el cambio de nombre. Mientras esto
 * esta a true no se conecta; al acabar el escaneo, la tarea rearma el
 * temporizador (revision independiente del 01-nov-2026). */
static volatile bool s_escaneando = false;
/* Espera del reintento de conexion, que se dobla en cada fallo seguido hasta 8 s
 * (ver reconnect_timer_cb). Se vuelve a 1 s en cuanto el driver acepta. */
static int s_reintento_ms = 1000;
/* SSID con el que se asocio DE VERDAD: es el que se guarda (no el que haya en
 * s_ssid cuando despierte la tarea, que podria haber cambiado entretanto). */
static char s_ssid_asociado[33];

/* NOMBRE DEL AP QUE HAY QUE GUARDAR (02-nov-2026). Cuando el cambio al otro
 * nombre lo pide el escaneo, el cambio se hace en RAM a proposito (para no
 * pisar lo que teclee el usuario). Pero entonces, en CADA arranque en frio, la
 * cabina vuelve a buscar: probar el nombre viejo -> no esta -> escanear (y el
 * escaneo se espacia hasta 5 min) -> cambiar. En la autocaravana eso son
 * minutos sin telemetria cada vez que se da el contacto, porque la P4 tarda
 * ~13 s en levantar su AP y las cabinas estan despiertas antes.
 *
 * Por eso, en cuanto el nombre nuevo CONSIGUE IP, se apunta en NVS: a partir de
 * ahi entra a la primera. Solo se guarda lo que ha funcionado (si el otro
 * nombre no llega a conectar, no se guarda nada) y se hace desde
 * wifi_aplicar_task, no desde el manejador de eventos. */
static volatile bool s_ssid_nuevo_pendiente = false;   /* el que se probo por el escaneo */
static volatile bool s_ssid_guardar = false;           /* ha conectado: apuntalo */

static void wifi_aplicar_ahora(void)
{
    /* Mientras se aplica, el reintento automatico sobra: esta funcion ya
     * desconecta, configura y conecta. Si saltara en medio, estaria conectando
     * con la configuracion de antes. */
    esp_timer_stop(s_reconnect_timer);
    /* DESCONECTAR -> CONFIGURAR -> CONECTAR (16-oct-2026, aviso del usuario:
     * "un cambio guardado en ajustes wifi implica un reinicio para que se
     * aplique"). Antes se configuraba ANTES de desconectar y sin mirar un solo
     * retorno: si el driver rechazaba el cambio (ESP_ERR_WIFI_STATE con la radio
     * a medio asociar) el aviso de la pantalla decia "Guardado, reconectando..."
     * y la placa seguia en la red anterior hasta el proximo arranque. */
    esp_err_t e = esp_wifi_disconnect();
    if (e != ESP_OK && e != ESP_ERR_WIFI_NOT_CONNECT)
        ESP_LOGW(TAG, "no he podido desconectar antes de aplicar el cambio (%s): sigo",
                 esp_err_to_name(e));

    esp_err_t e_cfg = wifi_configure_sta();
    if (e_cfg != ESP_OK) {
        /* Ni asi: se rearma la radio entera, que es lo que hace un reinicio pero
         * sin reiniciar (los manejadores de eventos y el socket UDP no se
         * pierden: el socket esta atado a INADDR_ANY y el netif sigue ahi). */
        ESP_LOGW(TAG, "el driver no acepta el cambio en caliente: rearmo la radio");
        esp_wifi_stop();
        e_cfg = wifi_configure_sta();
        if (e_cfg == ESP_OK) e_cfg = esp_wifi_start();
    }
    if (e_cfg == ESP_OK) {
        /* Si connect() devuelve error no se da por fallo: la configuracion nueva
         * YA esta puesta y lo reintenta el temporizador. Antes se llamaba sin
         * mirar nada y, cuando fallaba, la pantalla se quedaba sin red hasta el
         * reinicio. */
        /* El evento de la desconexion de arriba pudo rearmar el temporizador a
         * 0,5 s: se para otra vez para que no salte con la configuracion a
         * medio poner (revision del 01-nov-2026). */
        esp_timer_stop(s_reconnect_timer);
        esp_err_t ec = esp_wifi_connect();
        if (ec != ESP_OK) {
            ESP_LOGW(TAG, "connect devolvio %s: lo reintenta el temporizador (la "
                          "configuracion nueva ya esta puesta)", esp_err_to_name(ec));
            /* Y SE REARMA DE VERDAD (revision independiente del 01-nov-2026):
             * esta funcion ha parado el temporizador al entrar y, con la
             * estacion ya caida, esp_wifi_disconnect() no genera ningun evento
             * que lo rearme. El aviso de arriba decia "lo reintenta el
             * temporizador" y el temporizador estaba parado. */
            esp_timer_start_once(s_reconnect_timer, RECONNECT_DELAY_US);
        }
        char ssid_ahora[sizeof(s_ssid)];
        creds_copiar(ssid_ahora, sizeof(ssid_ahora), NULL, 0);
        ESP_LOGI(TAG, "Credenciales aplicadas y reconectando a '%s'", ssid_ahora);
    } else {
        ESP_LOGE(TAG, "NO he podido aplicar las credenciales nuevas (%s): la pantalla "
                      "sigue con la red anterior", esp_err_to_name(e_cfg));
        /* Igual que arriba: sin esto, si la estacion ya estaba caida se queda
         * sin reintentar (el temporizador se paro al entrar). */
        esp_timer_start_once(s_reconnect_timer, RECONNECT_DELAY_US);
    }
}

static void wifi_aplicar_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        /* Primero el escaneo (puede PEDIR el cambio de nombre) y despues el
         * cambio, si lo hay: al reves se aplicaria el cambio viejo. */
        if (s_escaneo_pedido) {
            s_escaneo_pedido = false;
            /* EL TEMPORIZADOR DE RECONEXION SE PARA MIENTRAS SE ESCANEA
             * (revision independiente del 01-nov-2026, y era un fallo de
             * verdad): el manejador de la desconexion lo arma a 0,5 s y el
             * escaneo bloqueante dura ~2 s, asi que a mitad de escaneo saltaba
             * reconnect_timer_cb() y llamaba esp_wifi_connect(). Escanear y
             * conectar a la vez ABORTA el escaneo (ESP_ERR_WIFI_STATE, ver
             * esp_wifi.h), asi que el escaneo se quedaba sin resultados, sin
             * cambio de nombre... y como el temporizador es de un solo tiro y
             * nadie miraba el retorno de connect, la cabina se podia quedar
             * desconectada para siempre. */
            /* El flag PRIMERO: si se para el temporizador antes de levantarlo,
             * un reconnect_timer_cb ya en marcha puede pasar su comprobacion y
             * conectar en mitad del escaneo (revision del 01-nov-2026). */
            s_escaneando = true;
            esp_timer_stop(s_reconnect_timer);
            log_redes_visibles();
            s_escaneando = false;
            if (s_aplicar_pendiente) {
                s_aplicar_pendiente = false;
                wifi_aplicar_ahora();      /* este ya conecta el mismo */
            } else {
                /* SIEMPRE se rearma, haya o no temporizador pendiente: si se
                 * pidio un escaneo, el manejador no armo el suyo, y sin esto la
                 * reconexion se quedaria parada. */
                esp_timer_start_once(s_reconnect_timer, RECONNECT_DELAY_US);
            }
            continue;
        }
        if (s_ssid_guardar) {
            s_ssid_guardar = false;
            /* La clave que hay AHORA (la del usuario, si la cambio) y el SSID
             * con el que se asocio de verdad. Bajo el cerrojo, los dos. */
            char pass[sizeof(s_pass)];
            creds_copiar(NULL, 0, pass, sizeof(pass));
            char ssid[sizeof(s_ssid)];
            strncpy(ssid, s_ssid_asociado, sizeof(ssid) - 1);
            ssid[sizeof(ssid) - 1] = '\0';
            if (ssid[0] && save_wifi_config(ssid, pass) == ESP_OK) {
                s_ssid_nuevo_pendiente = false;
                ESP_LOGW(TAG, "el nombre del AP '%s' queda guardado: en el proximo "
                              "arranque entra a la primera", ssid);
            } else {
                ESP_LOGW(TAG, "no he podido guardar el nombre '%s' (NVS): se seguira "
                              "descubriendo en cada arranque", ssid);
            }
        }
        if (!s_aplicar_pendiente) continue;
        s_aplicar_pendiente = false;   /* la peticion se coge AHORA */
        wifi_aplicar_ahora();
    }
}

bool udp_rx_set_credentials(const char *ssid, const char *pass)
{
    if (!ssid || !pass) return false;
    /* SIN SSID NO HAY RED (16-oct-2026): guardarlo dejaba la pantalla sin P4 y
     * sin vuelta atras -- el driver se configuraba con la cadena vacia y el
     * fallback de fabrica no saltaba, porque lo guardado se leia bien. Se
     * rechaza ANTES de tocar s_ssid: asi la red que ya funcionaba se queda como
     * estaba y no se pierde por un campo borrado sin querer. */
    if (ssid[0] == '\0') {
        ESP_LOGW(TAG, "SSID vacio: no lo guardo (no es una red)");
        return false;
    }
    /* Bajo el cerrojo (ver arriba) y guardando en NVS LO MISMO que se acaba de
     * dejar en memoria: los argumentos de quien llama, no una relectura de los
     * globales que otra tarea podria estar cambiando. */
    /* LA NVS PRIMERO Y LA RAM DESPUES (5-nov-2026, auditoria). Estaba al reves:
     * se copiaba a memoria y luego se intentaba guardar. Si la NVS fallaba, la
     * pantalla seguia trabajando con lo tecleado (bien) pero udp_rx_get_credentials
     * -- que lee la RAM -- devolvia el valor NO guardado, asi que al salir y
     * volver a Ajustes la referencia de "lo que hay" se recolocaba sobre el y la
     * fila Guardar/Cancelar se escondia: parecia guardado y al apagar volvia el
     * valor viejo. Ahora, si la NVS no lo acepta, la RAM tampoco cambia y la
     * pantalla lo dice. */
    /* LOS ARGUMENTOS, no los globales (revision independiente del 01-nov-2026):
     * esto leia s_ssid/s_pass fuera del cerrojo, y desde que hay un segundo
     * escritor (el cambio de nombre del AP) se podia guardar en NVS una pareja
     * mezclada, o el nombre alternativo que solo debe vivir en RAM. */
    esp_err_t err = save_wifi_config(ssid, pass);
    if (err != ESP_OK) {
        /* Sin NVS no se toca la RAM: lo que se va a aplicar es lo que hay, y el
         * guardado se da por fallido para que la fila siga pidiendo guardar. */
        ESP_LOGW(TAG, "No se pudo guardar la configuracion Wi-Fi en NVS (%s): "
                      "no aplico el cambio", esp_err_to_name(err));
        return false;
    }
    creds_guardar(ssid, pass);
    /* Lo que teclea el usuario manda: si habia un nombre de AP descubierto
     * esperando para guardarse, ya no tiene sentido (ver s_ssid_guardar). */
    s_ssid_nuevo_pendiente = false;
    s_ssid_guardar = false;
    /* EL TRABAJO DEL DRIVER VA EN SU PROPIA TAREA (16-oct-2026). Aqui se hacia
     * entero, en la tarea que llama -- que al guardar desde Ajustes es LA DE
     * LVGL, la que dibuja --, y el banco enseño el precio: justo despues de
     * guardar con una clave equivocada, la 3,5" se quedo MUDA por el puerto
     * serie durante minutos (sin panic y sin coredump: no fue un crash, se
     * quedo bloqueada). Aqui solo se deja PEDIDO; la secuencia (desconectar,
     * configurar, conectar y, si el driver rechaza el cambio, rearmar la radio)
     * la hace wifi_aplicar_task, donde bloquearse no deja la pantalla sin
     * refrescar ni al log sin escribir.
     *
     * OJO: por eso el resultado de APLICAR ya no se puede devolver (es
     * asincrono). Lo que se devuelve es si quedo GUARDADO en NVS; lo que pase al
     * aplicarlo sale en el log y en la etiqueta del enlace ("P4: sin red (busco
     * X)"), que es donde el usuario lo mira. */
    if (s_aplicar_task) {
        s_aplicar_pendiente = true;
        xTaskNotifyGive(s_aplicar_task);
        ESP_LOGI(TAG, "Credenciales guardadas: aplicando el cambio a '%s'", ssid);
    } else {
        /* Sin tarea (no deberia: se crea en udp_rx_start) se hace aqui, que es
         * como se hacia antes. */
        wifi_aplicar_ahora();
    }
    return err == ESP_OK;
}

/* Corre en la tarea del esp_timer, no en sys_evt: aqui si es seguro que el
 * reintento se retrase sin bloquear el procesado de otros eventos WiFi/IP.
 *
 * EL RETORNO SE MIRA (revision independiente del 01-nov-2026): este temporizador
 * es de UN SOLO TIRO. Si esp_wifi_connect() fallaba (por ejemplo porque habia un
 * escaneo en marcha: ESP_ERR_WIFI_STATE) no se reintentaba nunca y la cabina se
 * quedaba sin P4 hasta el siguiente reinicio. Ahora se re-arma; y si el error es
 * ESP_ERR_WIFI_CONN es que ya esta conectando o conectada, y ahi no hay nada
 * que hacer. */
static void reconnect_timer_cb(void *arg)
{
    (void)arg;
    /* Mientras se escanea NO se conecta: abortaria el escaneo (y con el, la
     * posibilidad de encontrar la P4 con el otro nombre). Se re-arma y se deja
     * que lo gobierne la tarea. */
    if (s_escaneando) {
        esp_timer_start_once(s_reconnect_timer, 1000 * 1000);
        return;
    }
    esp_err_t e = esp_wifi_connect();
    if (e == ESP_OK) { s_reintento_ms = 1000; return; }
    /* ESP_ERR_WIFI_CONN NO significa "ya esta conectada": es un error interno
     * del driver (esp_wifi.h). Si estamos asociados no hay nada que reintentar;
     * si no, se reintenta, porque este temporizador es de UN SOLO TIRO y si no
     * la cabina se queda sin P4 hasta el proximo reinicio. */
    if (s_asociado) { s_reintento_ms = 1000; return; }
    ESP_LOGD(TAG, "connect devolvio %s: reintento en %d ms", esp_err_to_name(e),
             s_reintento_ms);
    esp_timer_start_once(s_reconnect_timer, (uint64_t)s_reintento_ms * 1000);
    /* Espaciado 1-2-4-8 s (revision del 01-nov-2026): con un fallo persistente
     * no tiene sentido machacar al driver cada segundo. */
    if (s_reintento_ms < 8000) s_reintento_ms *= 2;
}

/* Vigilante del DHCP. La cabina puede asociarse y quedarse SIN IP: pasa cuando
 * la P4 se reinicia justo mientras se asocia, el DHCP no contesta y aqui nadie
 * lo vuelve a pedir. Antes se quedaba asi para siempre -- asociada, sin socket
 * y sin datos -- y solo se arreglaba desenchufandola. Ahora, si en 20 s no ha
 * llegado la IP, dhcp_timer_cb() para el dhcpc, se pone la IP FIJA de esta
 * placa (ver IP_FIJA_CABINA) y levanta WIFI_BIT_GOT_IP para que la tarea de
 * recepcion abra el socket. Paso el 30-sep-2026, en el banco y con la P4
 * reiniciandose.
 *
 * El plazo vive en DHCP_TIMEOUT_US, definido mas abajo junto a
 * DHCP_REINTENTO_US: aqui habia una segunda copia del mismo valor que no usaba
 * nadie y que se quedaba contando otra cosa en cuanto se tocara la de abajo
 * (auditoria del 27-oct-2026, X2). */

/* Si el DHCP de la P4 no contesta, la cabina se pone una direccion FIJA y sigue
 * funcionando. Es la pieza que fallaba: el servidor DHCP de la P4 se atasca de
 * vez en cuando (sobre todo tras un reinicio suyo) y la cabina se quedaba sin
 * datos hasta desenchufar la P4. La direccion de la P4 es fija (192.168.4.1,
 * esta en su firmware), asi que la cabina puede darse la .200 sin preguntar a
 * nadie.
 *
 * Por que la .200 y no otra: el DHCP de la P4 no tiene rango configurado, asi
 * que usa el de la IDF, que es desde la .2 hasta la .101 (empieza en la IP del
 * servidor + 1 y lo corta DHCPS_MAX_LEASE = 100 direcciones; ver
 * components/lwip/apps/dhcpserver/dhcpserver.c, dhcps_poll_set). La .200 queda
 * fuera de ese rango, asi que la P4 no se la puede dar a nadie mas y no hay
 * riesgo de que dos cacharros acaben con la misma IP.
 *
 * Antes de esto, al no llegar la IP, se desconectaba y reintentaba. Aquello
 * arreglaba el caso "asociada a medias" pero seguia dependiendo del DHCP; esto
 * lo elimina de la ecuacion. 1-oct-2026, a peticion del usuario: "que funcione
 * a veces si y otras no no me gusta". */
#define IP_FIJA_CABINA   "192.168.4.200"

/* PERO NO LA MISMA PARA LAS DOS PANTALLAS (auditoria del 13-oct-2026).
 *
 * La .200 fija vale mientras haya UNA cabina. Con las dos encendidas (la 3,5" y
 * la de 5", que es justo lo que se quiere poder hacer), si el DHCP de la P4
 * calla -- el fallo que esta IP fija existe para tapar -- las DOS se ponen la
 * .200 a la vez: conflicto ARP garantizado, y los dos enlaces se cruzan
 * precisamente cuando hay que repararlos. Ademas la P4 ya no puede distinguir
 * cual es cual en su tabla de latidos.
 *
 * Ahora la IP se deriva de la MAC: 192.168.4.200 + (ultimo octeto & 0x1F), o
 * sea de la .200 a la .219, todas FUERA del rango del DHCP de la IDF (.2-.101).
 * Son 32 direcciones para dos pantallas: la probabilidad de choque entre dos
 * MAC consecutivas cualesquiera es 1/32, y como mucho conviven dos. */
static void ip_fija_de_esta_placa(char *out, size_t n)
{
    uint8_t mac[6] = {0};
    if (esp_wifi_get_mac(WIFI_IF_STA, mac) != ESP_OK) {
        snprintf(out, n, IP_FIJA_CABINA);   /* sin MAC, la de siempre */
        return;
    }
    snprintf(out, n, "192.168.4.%u", 200u + (unsigned)(mac[5] & 0x1F));
}

/* Espera para el DHCP: 20 s la primera vez (la P4 puede estar arrancando), y
 * solo 5 s cuando venimos de la IP fija. El reintento de DHCP de una reconexion
 * BORRA la IP (esp_netif_dhcpc_start hace esp_netif_reset_ip_info), asi que son
 * segundos sin direccion: mejor pocos. Con el DHCP sano contesta en milisegundos
 * (medido: 50 ms), asi que 5 s de sobra. */
#define DHCP_TIMEOUT_US    (20 * 1000 * 1000)
#define DHCP_REINTENTO_US  (5 * 1000 * 1000)
static int64_t s_dhcp_espera_us = DHCP_TIMEOUT_US;

static void dhcp_timer_cb(void *arg)
{
    (void)arg;
    if (!s_asociado) return;                       /* ya se cayo sola */
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!netif) return;

    char ip_txt[16];
    ip_fija_de_esta_placa(ip_txt, sizeof(ip_txt));
    esp_netif_ip_info_t ip = { 0 };
    ip.ip.addr = esp_ip4addr_aton(ip_txt);
    ip.netmask.addr = esp_ip4addr_aton("255.255.255.0");
    ip.gw.addr = esp_ip4addr_aton("192.168.4.1");

    esp_err_t dstop = esp_netif_dhcpc_stop(netif);  /* no-op si no estaba andando */
    if (dstop != ESP_OK && dstop != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        ESP_LOGW(TAG, "no pude parar el DHCP del cliente: %s", esp_err_to_name(dstop));
    }
    if (esp_netif_set_ip_info(netif, &ip) != ESP_OK) {
        /* NO SE DEJA ASI (arbitraje del 13-nov): este temporizador es de UN
         * SOLO TIRO y rx_task espera WIFI_BIT_GOT_IP indefinidamente. Con un
         * return seco, la cabina se quedaba ASOCIADA y MUDA (sin telemetria, sin
         * latido, sin vigilante de mudez y sin OTA) hasta ciclar el contacto.
         * reconnect_timer_cb ya se re-arma en su rama de fallo; esta hace lo
         * mismo. No se fuerza la bandera de IP (un socket sin ruta no sirve):
         * se reintenta, y si insiste se suelta la asociacion para rehacerla. */
        ESP_LOGE(TAG, "no he podido ponerme la IP fija %s: reintento en %d ms",
                 ip_txt, DHCP_REINTENTO_US / 1000);
        if (++s_dhcp_fallos >= 3) {
            ESP_LOGW(TAG, "la IP fija falla %d veces: suelto la asociacion", s_dhcp_fallos);
            s_dhcp_fallos = 0;
            /* s_ip_fija=true para que la PROXIMA asociacion le de otra
             * oportunidad al DHCP con la ventana corta (ver el manejador de
             * STA_CONNECTED). Sin esto, tras 3 fallos de set_ip_info la cabina
             * entraba en ciclo asociar/desasociar sin volver nunca al DHCP
             * (arbitraje 13-nov). */
            s_ip_fija = true;
            esp_wifi_disconnect();
        }
        if (s_dhcp_timer)
            esp_timer_start_once(s_dhcp_timer, (uint64_t)DHCP_REINTENTO_US);
        return;
    }
    s_dhcp_fallos = 0;
    ESP_LOGW(TAG, "el DHCP no contesta: me pongo la IP fija %s"
                  " y sigo (la P4 esta en 192.168.4.1)", ip_txt);
    /* Que la IP quede en el log tambien cuando va bien: es lo que hace falta
     * para saber si las dos pantallas se han pisado alguna vez. */
    s_ip_fija = true;   /* ANTES del log: en este punto la IP es fija siempre */
    ESP_LOGI(TAG, "IP de esta cabina: %s (fija)", ip_txt);
    s_dhcp_espera_us = DHCP_REINTENTO_US;   /* la proxima vez, ventana corta */
    /* La tarea de recepcion espera esta bandera para abrir el socket. */
    xEventGroupSetBits(s_wifi_events, WIFI_BIT_GOT_IP);
    /* Y el nombre descubierto tambien se apunta por aqui (02-nov-2026): con IP
     * fija NO llega IP_EVENT_STA_GOT_IP, y sin esto el proximo arranque volvia
     * a escanear aunque hubiera funcionado. */
    if (s_ssid_nuevo_pendiente && s_aplicar_task) {
        s_ssid_guardar = true;
        xTaskNotifyGive(s_aplicar_task);
    }
}

/* El otro nombre del AP de la P4, o NULL si el SSID que hay no es ninguno de
 * los dos (entonces lo tecleo el usuario y no se toca). */
static const char *wifi_otro_nombre(const char *ssid)
{
    if (strcmp(ssid, WIFI_SSID_HOY)   == 0) return WIFI_SSID_NUEVO;
    if (strcmp(ssid, WIFI_SSID_NUEVO) == 0) return WIFI_SSID_HOY;
    return NULL;
}

/* Deja PEDIDO el cambio al otro nombre (lo aplica wifi_aplicar_task, que es la
 * unica que puede hablar con el driver sin bloquear a nadie).
 *
 * LEER, DECIDIR Y ESCRIBIR BAJO EL MISMO CERROJO (revision independiente del
 * 01-nov-2026): antes se copiaban las credenciales, se decidia fuera del
 * cerrojo y se volvian a escribir, asi que un guardado del usuario entre medias
 * se perdia -- la RAM se quedaba con el nombre alternativo y la clave VIEJA, y
 * el NVS con lo que tecleo el usuario. */
static void wifi_pedir_otro_nombre(const char *observado)
{
    if (!s_aplicar_task) {
        ESP_LOGW(TAG, "la P4 no aparece con el nombre guardado y no hay tarea que "
                      "pruebe el otro nombre");
        return;
    }
    char antes[sizeof(s_ssid)] = {0}, ahora[sizeof(s_ssid)] = {0};
    CREDS_LOCK();
    /* Solo si las credenciales SIGUEN siendo las del escaneo: si el usuario ha
     * guardado otra cosa entre el escaneo y este cerrojo, manda lo suyo. */
    const char *otro = (observado && strcmp(s_ssid, observado) == 0)
                     ? wifi_otro_nombre(s_ssid) : NULL;
    if (otro) {
        snprintf(antes, sizeof(antes), "%s", s_ssid);
        strncpy(s_ssid, otro, sizeof(s_ssid) - 1);
        s_ssid[sizeof(s_ssid) - 1] = '\0';
        snprintf(ahora, sizeof(ahora), "%s", s_ssid);
    }
    CREDS_UNLOCK();
    if (ahora[0] == '\0') return;
    ESP_LOGW(TAG, "la P4 no aparece como '%s': pruebo con '%s' (los dos nombres "
                  "del AP; si entra, se guarda)", antes, ahora);
    s_ssid_nuevo_pendiente = true;
    s_aplicar_pendiente = true;
    xTaskNotifyGive(s_aplicar_task);
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)data;
    if (base == WIFI_EVENT) {
        switch (id) {
            case WIFI_EVENT_STA_START:
                ESP_LOGI(TAG, "STA start");
                /* A5-10 (auditoria del 29-nov-2026): el retorno NO se miraba.
                 * Este camino es de un solo disparo (el evento no se repite):
                 * si esp_wifi_connect() falla aqui (ESP_ERR_WIFI_STATE, visto
                 * en vivo con un escaneo en marcha) nadie rearmaba el
                 * temporizador de reconexion y rx_task se quedaba esperando
                 * GOT_IP para siempre: cabina muda hasta ciclar el contacto.
                 * Mismo patron que reconnect_timer_cb. */
                {
                    esp_err_t e = esp_wifi_connect();
                    if (e != ESP_OK && !s_asociado) {
                        ESP_LOGW(TAG, "connect en STA_START devolvio %s: "
                                      "reintento en %d ms",
                                 esp_err_to_name(e), s_reintento_ms);
                        esp_timer_start_once(s_reconnect_timer,
                                             (uint64_t)s_reintento_ms * 1000);
                        if (s_reintento_ms < 8000) s_reintento_ms *= 2;
                    }
                }
                break;
            case WIFI_EVENT_STA_CONNECTED:
                s_asociado = true;
                /* A5-11 (auditoria del 29-nov-2026): el comentario de abajo
                 * decia "al asociar se vuelve a 1 s" pero NADIE lo hacia: tras
                 * una recuperacion no mediada por un connect() con exito, la
                 * proxima caida arrancaba con el espaciado viejo (hasta 8 s).
                 * Se resetea AQUI, en el momento real de la asociacion. */
                s_reintento_ms = 1000;
                char ssid_ahora[sizeof(s_ssid)];
                creds_copiar(ssid_ahora, sizeof(ssid_ahora), NULL, 0);
                ESP_LOGI(TAG, "Asociado a %s", ssid_ahora);
                /* Apuntar el SSID con el que se asocio DE VERDAD: es el que se
                 * guardara cuando haya IP (ver s_ssid_asociado). */
                {
                    char ap_ssid[33] = {0};
                    wifi_ap_record_t rec;
                    if (esp_wifi_sta_get_ap_info(&rec) == ESP_OK) {
                        snprintf(ap_ssid, sizeof(ap_ssid), "%s",
                                 (const char *)rec.ssid);
                    }
                    /* Solo se apunta el SSID que el AP DICE que es. Si la
                     * consulta falla no se guarda nada: mejor no apuntar un
                     * nombre que no sabemos si es el que ha funcionado
                     * (revision independiente del 02-nov-2026). */
                    if (ap_ssid[0]) {
                        strncpy(s_ssid_asociado, ap_ssid, sizeof(s_ssid_asociado) - 1);
                        s_ssid_asociado[sizeof(s_ssid_asociado) - 1] = '\0';
                    } else {
                        s_ssid_asociado[0] = '\0';
                    }
                }
                /* La senal se mide AQUI, en la tarea de eventos del Wi-Fi, y se
                 * guarda: la pantalla solo lee el numero guardado. Antes se
                 * media en la tarea de recepcion (que necesita un paquete) y por
                 * eso una cabina asociada y muda ensenaba "0 dBm", un valor que
                 * no existe y despista mas que ayuda. */
                {
                    wifi_ap_record_t ap_rec;
                    if (esp_wifi_sta_get_ap_info(&ap_rec) == ESP_OK) {
                        s_rssi_cache = ap_rec.rssi;
                        s_rssi_us = esp_timer_get_time();
                        ESP_LOGI(TAG, "Senal de la P4: %d dBm", s_rssi_cache);
                    }
                }
                /* Si venimos de la IP fija (el DHCP fallo la vez anterior), se
                 * le da otra oportunidad al DHCP aprovechando esta reconexion:
                 * asi el sistema vuelve solo a lo normal y la P4 vuelve a ver su
                 * concesion. Si no contesta en la ventana corta, dhcp_timer_cb
                 * vuelve a poner la IP fija y seguimos funcionando. */
                if (s_ip_fija) {
                    esp_netif_t *n = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
                    /* La marca se quita SOLO si el cliente DHCP arranca de verdad:
                     * si el arranque falla y la quitamos igual, no se vuelve a
                     * intentar nunca mas y la cabina se queda con la IP fija para
                     * siempre (y la P4, que mira sus concesiones, creyendo que el
                     * enlace esta roto aunque funcione). */
                    if (n && esp_netif_dhcpc_start(n) == ESP_OK) {
                        s_ip_fija = false;
                        ESP_LOGW(TAG, "venia con IP fija: le doy otra oportunidad al DHCP");
                    } else {
                        ESP_LOGW(TAG, "no he podido rearrancar el DHCP: sigo con la IP fija");
                    }
                }
                /* A partir de aqui, la IP tiene que llegar en s_dhcp_espera_us. */
                esp_timer_stop(s_dhcp_timer);      /* no-op si no estaba armado */
                esp_timer_start_once(s_dhcp_timer, s_dhcp_espera_us);

                s_redes_fallos_seguidos = 0;   /* la proxima caida vuelve a diagnosticar rapido */
                break;
            case WIFI_EVENT_STA_DISCONNECTED: {
                s_asociado = false;
                wifi_event_sta_disconnected_t *d = (wifi_event_sta_disconnected_t *)data;
                ESP_LOGW(TAG, "Desconectado reason=%d, siguiente intento en 0.5s",
                         d ? d->reason : -1);
                /* Con NO_AP_FOUND (201) el mensaje solo no basta: dice que no
                 * la encuentra, pero no si es que no esta, si esta con otro
                 * nombre o si la esta descartando por el cifrado. Se lista lo
                 * que ve, de vez en cuando para no llenar el log ni pasarse el
                 * dia escaneando. AUTH_FAIL y el timeout del 4-way se miran
                 * tambien: si la cabina se quedo con el nombre equivocado, el
                 * sintoma es justo ese (la red existe pero no se puede entrar),
                 * y sin esto no volveria a escanear nunca.
                 *
                 * EL ESCANEO NO SE HACE AQUI (ver el comentario del backoff):
                 * bloquea ~2 s y esto corre en la tarea de eventos del sistema.
                 * Se PIDE y lo hace wifi_aplicar_task. */
                if (d && (d->reason == WIFI_REASON_NO_AP_FOUND ||
                          d->reason == WIFI_REASON_AUTH_FAIL ||
                          d->reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT)) {
                    /* Sin tarea NO se escanea aqui (no bloquear 2 s la tarea de
                     * eventos del sistema para nada: sin tarea tampoco se puede
                     * cambiar de nombre). La tarea se crea en udp_rx_start
                     * ANTES de encender la radio, asi que esto no deberia
                     * pasar. */
                    if (s_aplicar_task) {
                        s_escaneo_pedido = true;
                        xTaskNotifyGive(s_aplicar_task);
                    }
                }
                /* BIT_CONNECTED ya no existe (H-43): solo queda GOT_IP que limpiar. */
                xEventGroupClearBits(s_wifi_events, WIFI_BIT_GOT_IP);
                s_dhcp_fallos = 0;   /* cada asociacion empieza a contar de cero */
                esp_timer_stop(s_dhcp_timer);        /* sin IP que esperar */
                esp_timer_stop(s_reconnect_timer);   /* no-op si no estaba armado */
                /* Si la tarea esta escaneando, NO se arma: saltaria en mitad
                 * del escaneo y lo abortaria. Lo rearma la tarea al acabar. */
                /* ESPACIADO 1-2-4-8 s, QUE ANTES NO SE APLICABA (auditoria del
                 * 25-nov-2026, H-42): el temporizador se armaba siempre a 0,5 s
                 * fijos y s_reintento_ms no decidia nada -- con la P4 apagada,
                 * un intento por segundo durante horas y una linea de log por
                 * intento. Aqui se usa la escalera de verdad; al asociar se
                 * vuelve a 1 s (STA_CONNECTED, A5-11 del 29-nov-2026). */
                if (!s_escaneando) {
                    const uint32_t espera_ms = s_reintento_ms;
                    esp_timer_start_once(s_reconnect_timer,
                                         (uint64_t)espera_ms * 1000);
                    if (s_reintento_ms < 8000) s_reintento_ms *= 2;
                    if (s_reintento_ms > 8000) s_reintento_ms = 8000;
                }
                break;
            }
            default: break;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "IP: " IPSTR " GW: " IPSTR,
                 IP2STR(&ev->ip_info.ip), IP2STR(&ev->ip_info.gw));
        s_ip_fija = false;                     /* IP del DHCP: lo normal */
        s_dhcp_espera_us = DHCP_TIMEOUT_US;    /* y la ventana, la de siempre */
        esp_timer_stop(s_dhcp_timer);          /* ya tenemos IP: no hay nada que vigilar */
        /* Ha entrado con el nombre que se descubrio: ahora si, se apunta. */
        if (s_ssid_nuevo_pendiente && s_aplicar_task) {
            s_ssid_guardar = true;
            xTaskNotifyGive(s_aplicar_task);
        }
        xEventGroupSetBits(s_wifi_events, WIFI_BIT_GOT_IP);
    }
}

/* Vigilante de mudez: lo llama la tarea de recepcion cada vez que el socket se
 * queda sin paquete (espera de 2 s), NUNCA la tarea de dibujo. Ver el comentario
 * de SIN_DATOS_US arriba. */
static void vigila_datos(void)
{
    if (!s_asociado) {
        /* Sin asociacion ya hay reconexion en marcha: aqui no se toca nada. */
        s_aviso_mudez_dado = false;
        return;
    }
    int64_t ahora = esp_timer_get_time();
    int64_t ref = ultimo_rx_leer();
    if (s_escucha_desde_us > ref) ref = s_escucha_desde_us;
    if (s_ultimo_intento_us > ref) ref = s_ultimo_intento_us;
    if (ref == 0) return;                      /* todavia no escuchamos */

    int64_t mudo_us = ahora - ref;
    int64_t umbral = (s_sin_datos_intentos < SIN_DATOS_TOLERANCIA) ? SIN_DATOS_US
                                                                  : SIN_DATOS_US_LARGO;
    if (mudo_us < umbral) {
        s_aviso_mudez_dado = false;
        return;
    }
    if (!s_aviso_mudez_dado) {
        ESP_LOGW(TAG, "asociada pero SIN DATOS desde hace %lld s: fuerzo reconexion "
                      "(intento %d)", (long long)(mudo_us / 1000000),
                 s_sin_datos_intentos + 1);
        s_aviso_mudez_dado = true;
    }
    s_sin_datos_intentos++;
    s_ultimo_intento_us = ahora;
    esp_wifi_disconnect();   /* el evento DISCONNECTED rearma el reintento de 0,5 s */
}

/* Manda el latido a la P4 (ver mini_proto.h). Lo llama la tarea de recepcion,
 * que es la unica que sabe cuanto llevamos sin datos, y va limitado a uno cada
 * 2 s. Para que sirve: la P4 no tiene forma de saber si su telemetria llega,
 * asi que se lo decimos nosotros; y el latido en si le demuestra que la subida
 * funciona. Con eso la P4 puede reparar el AP en segundos en vez de a ciegas. */
static void manda_latido(int sock)
{
    static int64_t ultimo_us = 0;
    int64_t ahora = esp_timer_get_time();
    if (ultimo_us != 0 && (ahora - ultimo_us) < 2 * 1000 * 1000) return;
    ultimo_us = ahora;

    mini_latido_t l;
    memset(&l, 0, sizeof(l));
    l.magic   = MINI_LATIDO_MAGIC;
    /* MINI_LATIDO_VERSION Y NO MINI_PROTO_VERSION (auditoria del 27-oct-2026,
     * B1/p4-net-04): el latido es su propio struct de 12 bytes, asi que su
     * version tiene que poder subir SOLA. Atada a la del struct grande, el dia
     * que se suba esa por un cambio que el latido ni usa, la P4 se queda
     * exigiendo la nueva y tira los latidos de toda cabina sin regrabar; y al
     * reves, un cambio del latido obligaria a subir la telemetria entera. Hoy
     * las dos valen 5, asi que el cable no cambia: es solo desacoplarlas. */
    l.version = MINI_LATIDO_VERSION;
    /* Y LA VERSION DE TELEMETRIA, en el primer byte del relleno (_pad_lat, sin
     * cambiar el tamano de 12). Auditoria del 25-nov-2026, H-6: es el UNICO canal
     * que tiene la P4 para saber que hablar dos versiones distintas no es "la
     * bajada rota". Una cabina sin regrabar manda 0 y la P4 lo interpreta como
     * "no lo dice". */
    l._pad_lat[0] = MINI_PROTO_VERSION;
    int64_t t_rx = ultimo_rx_leer();
    /* 'ref = 0' ES "NUNCA HE RECIBIDO NADA" Y HAY QUE MANDARLO ASI (auditoria del
     * 25-nov-2026, H-27). Antes se usaba s_escucha_desde_us como respaldo, que
     * siempre esta puesto, asi que la rama del -1 era inalcanzable y la P4 -- que
     * tiene escrita justo esa excepcion -- nunca la veia. Lo que si hace falta es
     * contarle a la P4 que "nunca" no es lo mismo que "llevo N s": si una cabina
     * no acepta NI UNA trama (firmware de otra version, por ejemplo), mandar un
     * numero creciente hace que la P4 reinicie su AP creyendo que la bajada esta
     * rota. */
    int64_t ref = t_rx;
    /* El campo es int16 en el protocolo: se SATURA en vez de dar la vuelta.
     * A las 9 h 6 min de silencio el valor se volvia negativo y la P4 dejaba de
     * creerse el latido justo cuando mas falta hacia (auditoria del
     * 13-oct-2026). 32000 cabe de sobra en int16 y la P4 lo lee como "mudo". */
    int64_t seg = (ref == 0) ? -1 : (ahora - ref) / 1000000;
    if (seg > 32000) seg = 32000;
    l.seg_sin_datos = (int16_t)seg;
    l.ip_fija = s_ip_fija ? 1 : 0;
    l.crc32 = esp_crc32_le(0, (const uint8_t *)&l, sizeof(l) - sizeof(uint32_t));

    struct sockaddr_in dst = {0};
    dst.sin_family      = AF_INET;
    dst.sin_port        = htons(MINI_LATIDO_UDP_PORT);
    dst.sin_addr.s_addr = inet_addr("192.168.4.1");   /* la P4 */
    int n = sendto(sock, &l, sizeof(l), 0, (struct sockaddr *)&dst, sizeof(dst));
    if (n != (int)sizeof(l)) {
        static uint32_t fallos = 0;
        if ((++fallos % 15) == 1) {
            ESP_LOGW(TAG, "no he podido mandar el latido a la P4 (errno=%d, %lu fallos)",
                     errno, (unsigned long)fallos);
        }
    }
}

static void rx_task(void *arg)
{
    (void)arg;

    xEventGroupWaitBits(s_wifi_events, WIFI_BIT_GOT_IP,
                        pdFALSE, pdTRUE, portMAX_DELAY);
    /* El rumbo GPS (canal de navegacion, puerto 4244) va en su propia tarea y
     * arranca cuando ya hay IP, igual que esta. Se llama UNA vez: rx_task solo
     * se crea una vez y udp_nav_start es idempotente. */
    udp_nav_start();
    /* Crear (o recrear) el socket con reintento. Antes un fallo aqui hacia
     * vTaskDelete -> la tarea moria para siempre y la 3.5" se quedaba muda
     * hasta reboot, mientras que udp_tx.c (el emisor, en la P4) ya tenia este
     * mismo fallo arreglado con reintento cada 5s. Detectado auditando el
     * 07-sep-2026. */
    struct sockaddr_in bind_addr = {0};
    bind_addr.sin_family      = AF_INET;
    bind_addr.sin_port        = htons(MINI_PROTO_UDP_PORT);
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);

    int sock = -1;
    while (sock < 0) {
        sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock < 0) {
            ESP_LOGE(TAG, "socket() fallo: errno=%d (reintento en 5s)", errno);
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        if (bind(sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0) {
            ESP_LOGE(TAG, "bind(:%d) fallo: errno=%d (reintento en 5s)",
                     MINI_PROTO_UDP_PORT, errno);
            close(sock);
            sock = -1;
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
    }
    ESP_LOGI(TAG, "Escuchando UDP :%d (sizeof(mini_msg_t)=%u)",
             MINI_PROTO_UDP_PORT, (unsigned)sizeof(mini_msg_t));

    /* Espera maxima de 2 s: asi esta tarea se despierta aunque no llegue nada y
     * puede vigilar si el enlace se ha quedado mudo (ver vigila_datos). Antes se
     * quedaba bloqueada en recvfrom para siempre y una cabina asociada pero muda
     * no se enteraba de nada. */
    struct timeval espera = { .tv_sec = 2, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &espera, sizeof(espera));
    s_escucha_desde_us = esp_timer_get_time();

    uint8_t buf[256];
    struct sockaddr_in src;
    /* IP fija del AP de la P4 (igual que P4_URL en p4_api.c): es el gateway
     * por defecto de cualquier SoftAP de ESP-IDF, y esta pantalla es una
     * STA asociada a el, no otra cosa. Cualquier otro emisor en la misma
     * red (un vecino, un dispositivo ajeno) que mandara algo con el formato
     * correcto se aceptaba igual -- sin autenticacion, es la unica valla.
     * Detectado auditando el 07-sep-2026. */
    const in_addr_t p4_addr = inet_addr("192.168.4.1");

    for (;;) {
        /* recvfrom() SOBREESCRIBE slen con el tamano real de src; sin
         * resetearlo antes de cada llamada, una iteracion que lo dejara mas
         * corto de lo normal se arrastraria a las siguientes. */
        socklen_t slen = sizeof(src);
        int n = recvfrom(sock, buf, sizeof(buf), 0,
                         (struct sockaddr *)&src, &slen);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                /* Ni un paquete en la espera de 2 s: es lo normal cuando la P4
                 * arranca o se reinicia. Se aprovecha para decirle a la P4 como
                 * la vemos (latido) y para comprobar si llevamos demasiado
                 * tiempo mudos. No se avisa en el log. */
                manda_latido(sock);
                vigila_datos();
                continue;
            }
            ESP_LOGW(TAG, "recvfrom errno=%d", errno);
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (src.sin_addr.s_addr != p4_addr) {
            ESP_LOGW(TAG, "drop: origen %s no es la P4",
                     inet_ntoa(src.sin_addr));
            s_msgs_bad++;
            manda_latido(sock);   /* tambien al DESCARTAR (08-nov-2026) */
            continue;
        }
        if (n != (int)sizeof(mini_msg_t)) {
            /* LA VERSION SE MIRA TAMBIEN AQUI (auditoria del 14-oct-2026): el
             * chequeo de tamano iba ANTES que el de version, asi que con un
             * firmware de otro tamano el log (y la pantalla) solo decian
             * "tam 38 != 40" y nunca se enteraba nadie de QUE version hablaba
             * el otro. Un byte, si es que llego.
             *
             * El byte es el 0, NO el 1 (auditoria del 16-oct-2026): 'version'
             * es el PRIMER campo de mini_msg, y el byte 1 es utc_off_quince --
             * el desfase horario en cuartos de hora. Leyendo el 1, Ajustes
             * decia "38B v8" cuando la P4 hablaba v5 (8 = +2 h de desfase). */
            int v = (n >= 1) ? (int)((const uint8_t *)buf)[0] : -1;
            ESP_LOGW(TAG, "drop: tam %d != %u (version %d)", n,
                     (unsigned)sizeof(mini_msg_t), v);
            s_msgs_bad++;
            if (v >= 0) s_ver_descartada = (uint8_t)v;   /* A6-04: aviso en pantalla */
            manda_latido(sock);
            continue;
        }
        const mini_msg_t *msg = (const mini_msg_t *)buf;
        /* H-26 (auditoria del 29-nov-2026): se aceptan la version de esta
         * pantalla (6) y la 5, que es la misma trama con los contadores del
         * viaje sin garantia (P4 grabada antes de la 6). Otras versiones se
         * descartan como siempre. */
        if (msg->version < MINI_PROTO_VERSION_MIN_ACEPTADA ||
            msg->version > MINI_PROTO_VERSION) {
            ESP_LOGW(TAG, "drop: version %u (esta pantalla habla la %u)",
                     msg->version, (unsigned)MINI_PROTO_VERSION);
            s_msgs_bad++;
            s_ver_descartada = msg->version;            /* A6-04 */
            manda_latido(sock);
            continue;
        }
        uint32_t expected = esp_crc32_le(0, buf, sizeof(mini_msg_t) - sizeof(uint32_t));
        if (expected != msg->crc32) {
            ESP_LOGW(TAG, "drop: crc 0x%08lx != 0x%08lx",
                     (unsigned long)msg->crc32, (unsigned long)expected);
            s_msgs_bad++;
            manda_latido(sock);
            continue;
        }
        s_p4_ver = msg->version;              /* A6-04 */
        s_ver_descartada = 0;                 /* trama buena: se acabo el aviso */
        data_model_update_from_msg(msg);
        reloj_set_desde_p4(msg->epoch_local, (int)(int8_t)msg->utc_off_quince);
        ultimo_rx_marcar();   /* enlace vivo: ver udp_rx_enlace() */
        s_sin_datos_intentos = 0;                /* llego un paquete: escalera a cero */
        s_aviso_mudez_dado = false;
        manda_latido(sock);                      /* y se lo contamos a la P4 */
        if (s_asociado && esp_timer_get_time() - s_rssi_us > 2000000) {
            wifi_ap_record_t ap;
            if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
                s_rssi_cache = ap.rssi;
                s_rssi_us = esp_timer_get_time();
            }
        }
        s_msgs_ok++;

        /* El reloj de la P4 es lo unico que permite contar lo que dura una
         * parada (esta pantalla no tiene RTC). Se avisa UNA vez cuando llega y
         * otra si se pierde, para que no haya que adivinar por que una parada
         * no se abre: sin fecha valida no se abre, y punto. */
        {
            static bool tenia_fecha = false;
            bool hay = (msg->epoch_local != 0);
            if (hay != tenia_fecha) {
                if (hay) {
                    /* epoch_local ya viene en hora local de la P4, asi que se
                     * desmonta a mano en vez de con localtime(), que aqui
                     * aplicaria un huso que esta pantalla no tiene puesto. */
                    uint32_t t = msg->epoch_local;
                    uint32_t seg = t % 86400u;
                    uint32_t dias = t / 86400u;
                    ESP_LOGI(TAG, "Reloj de la P4 recibido: dia %lu, hora %02lu:%02lu "
                                  "-> las paradas ya se pueden contar",
                             (unsigned long)dias,
                             (unsigned long)(seg / 3600), (unsigned long)((seg / 60) % 60));
                } else {
                    ESP_LOGW(TAG, "La P4 ha dejado de dar la hora: las paradas "
                                  "no se podran abrir ni cerrar");
                }
                tenia_fecha = hay;
            }
        }

        if ((s_msgs_ok % 10) == 1) {
            ESP_LOGI(TAG, "RX OK #%lu (bad=%lu) from %s soc=%d.%d V=%d.%02d I=%ld mA "
                          "agua limpia=%u grises=%u gps=%u",
                     (unsigned long)s_msgs_ok, (unsigned long)s_msgs_bad,
                     inet_ntoa(src.sin_addr),
                     msg->shunt_soc_deci / 10, msg->shunt_soc_deci % 10,
                     msg->shunt_voltage_centi / 100, msg->shunt_voltage_centi % 100,
                     (long)msg->shunt_current_milli,
                     msg->water_clean, msg->water_gray, msg->gps_estado);
            /* Las aguas se dejan en el log a proposito: salio de depurar por que
             * el aviso de grises no se veia, y resulto util para distinguir "no
             * llega el dato" de "llega y no se pinta". Cuesta una linea cada 10
             * paquetes. */
        }
    }
}

void udp_rx_start(void)
{
    /* El cerrojo de escritura de la NVS del Wi-Fi se crea AQUI, en el arranque y
     * antes de que haya tareas guardando (revision independiente del
     * 02-nov-2026): crearlo al primer uso con doble comprobacion podia dejar dos
     * mutex distintos justo en el primer guardado concurrente. */
    config_storage_nvs_lock_init();
    load_or_init_credentials();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    s_wifi_events = xEventGroupCreate();

    const esp_timer_create_args_t timer_args = {
        .callback = reconnect_timer_cb,
        .name = "wifi_reconnect",
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &s_reconnect_timer));

    const esp_timer_create_args_t dhcp_args = {
        .callback = dhcp_timer_cb,
        .name = "wifi_dhcp",
    };
    ESP_ERROR_CHECK(esp_timer_create(&dhcp_args, &s_dhcp_timer));

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                 on_wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                 on_wifi_event, NULL));

    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    /* El cerrojo de las credenciales, ANTES de la primera lectura que puede
     * coincidir con la tarea de la UI (ver creds_copiar). */
    s_cred_mtx = xSemaphoreCreateMutex();
    if (!s_cred_mtx) ESP_LOGE(TAG, "sin mutex de credenciales: se sigue sin el");
    wifi_configure_sta();
    /* La tarea que aplica los cambios de red (ver wifi_aplicar_task): existe
     * para que el guardado desde Ajustes no llame al driver desde la tarea de
     * LVGL, y para que el escaneo de "¿la P4 se ha renombrado?" no bloquee la
     * tarea de eventos del sistema. SE CREA ANTES DE ENCENDER LA RADIO
     * (revision independiente del 01-nov-2026): si se creaba despues, una
     * desconexion temprana se encontraba s_aplicar_task == NULL. */
    if (xTaskCreate(wifi_aplicar_task, "wifi_aplicar", 4096, NULL, 3,
                    &s_aplicar_task) != pdPASS) {
        s_aplicar_task = NULL;
        ESP_LOGW(TAG, "sin tarea para aplicar credenciales: se aplicaran en quien llame");
    }

    ESP_ERROR_CHECK(esp_wifi_start());

    /* SIN AHORRO DE ENERGIA (17-oct-2026). Por defecto el driver duerme la radio
     * entre balizas (WIFI_PS_MIN_MODEM), y en esta red eso se paga en latencia:
     * medido en el banco, un ping a la P4 tarda ~350 ms y la descarga por HTTP
     * va a ~20-47 KB/s, con la ventana TCP pequena de LwIP. La OTA de una
     * pantalla son 2,2 MB: a ese ritmo tarda mas de un minuto y la conexion
     * acaba cortandose a mitad (el AP descarta tramas de la estacion dormida y
     * el P4 ve un reset). Esta pantalla va alimentada por el vehiculo, asi que
     * no merece la pena ahorrar miliamperios a cambio de eso: se apaga el ahorro
     * y la misma descarga baja de 50 s a unos 15. */
    esp_wifi_set_ps(WIFI_PS_NONE);

    uint8_t mac[6];
    esp_wifi_get_mac(WIFI_IF_STA, mac);
    ESP_LOGI(TAG, "STA listo. MAC=" MACSTR " esperando IP por DHCP...", MAC2STR(mac));

    if (xTaskCreate(rx_task, "udp_rx", 4096, NULL, 4, NULL) != pdPASS) {
        /* Sin esto la pantalla se queda sin telemetria de la P4 para
         * siempre, en silencio -- STA conectada y todo, pero muda. */
        ESP_LOGE(TAG, "xTaskCreate(rx_task) fallo: SIN telemetria de la P4");
    }

}

/* Estado del enlace para la pantalla de informacion. Devuelve el SSID que se
 * esta buscando, si estamos asociados, la senal (solo si lo estamos) y cuantos
 * segundos llevamos sin recibir un mensaje valido de la P4 (-1 = nunca). */
void udp_rx_enlace(char *ssid, size_t ssid_len, bool *asociado,
                   int *rssi_dbm, int *seg_sin_datos)
{
    if (ssid && ssid_len) creds_copiar(ssid, ssid_len, NULL, 0);   /* bajo cerrojo */
    if (asociado) *asociado = s_asociado;
    if (rssi_dbm) {
        /* Numero guardado: NO se llama aqui a la API de Wi-Fi. Quien pregunta
         * puede ser la tarea de dibujo, y bloquearla es un reinicio (ver
         * arriba). Si nunca se ha medido, 0. */
        *rssi_dbm = s_asociado ? s_rssi_cache : 0;
    }
    if (seg_sin_datos) {
        int64_t t = ultimo_rx_leer();
        *seg_sin_datos = (t == 0) ? -1 : (int)((esp_timer_get_time() - t) / 1000000);
    }
}

/* (Aqui vivia udp_rx_diagnostico(); se borro en la auditoria del 25-nov-2026,
 * H-31: no la llamaba nadie desde que Ajustes dejo de enseñar el motivo del
 * descarte, y mantenia tres campos bajo cerrojo en el camino caliente.) */

