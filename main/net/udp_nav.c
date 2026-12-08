/* udp_nav.c - Receptor del canal de navegacion de la P4 (mini_nav_t, :4244).
 *
 * POR QUE UN CANAL APARTE (07-dic-2026). La telemetria de 4242 es un struct de
 * 40 bytes que la P4 y las cabinas ya grabadas comparten byte a byte: meter
 * posicion y rumbo ahi obligaria a subir la version y a regrabar las dos
 * placas a la vez. El rumbo GPS es un extra (solo lo usa la brujula de esta
 * pantalla) y pesa 24 bytes, asi que viaja en su propio puerto y su propia
 * version. Una cabina sin este receptor simplemente no lo escucha y sigue
 * funcionando igual.
 *
 * Se arranca cuando ya hay IP (lo llama rx_task tras WIFI_BIT_GOT_IP) y hace
 * lo mismo que el receptor de telemetria: recvfrom con espera de 2 s para
 * poder salir del bucle, origen SOLO la P4 (192.168.4.1), tamano exacto,
 * magic/version y CRC32 antes de tocar el modelo de datos.
 *
 * Un error de formato no puede inundar el log: los paquetes llegan a 1 Hz y
 * una cabina con el puerto mal configurado los tiraria todos para siempre. Se
 * cuentan y se avisa uno de cada NAV_AVISO_CADA.
 */
#include "udp_nav.h"
#include "mini_proto.h"
#include "../data_model.h"
#include "esp_log.h"
#include "esp_crc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include <string.h>
#include <errno.h>
#include <stddef.h>
#include <sys/time.h>   /* struct timeval: SO_RCVTIMEO */

static const char *TAG = "udp_nav";

/* Misma pila y prioridad que rx_task: hace el mismo trabajo (recibir y
 * validar) y no debe quedarse sin CPU detras de la UI. */
#define NAV_TASK_STACK   4096
#define NAV_TASK_PRIO    4

/* Misma espera que la telemetria: 2 s. Asi la tarea vuelve a mirar el socket
 * aunque no llegue nada (y el SO_RCVTIMEO de abajo es el que la despierta). */
#define NAV_ESPERA_S     2

/* Un aviso cada N descartes. Con paquetes a 1 Hz, 20 son 20 s de racha mala;
 * suficiente para enterarse sin llenar el log. */
#define NAV_AVISO_CADA   20

static uint32_t s_malos;   /* descartes (solo lo toca la tarea) */

/* Diagnostico de la recepcion (08-dic-2026). Hasta esta version una trama
 * buena no decia nada: si la brujula no aprendia, no habia forma de saber si es
 * que el 4244 no llegaba o si llegaba y el problema era otro. Se avisa UNA vez
 * al arrancar y cada vez que cambia 'has', que es lo que interesa en el banco y
 * en la furgo. */
static bool    s_visto;
static uint8_t s_has_antes;

/* Fallos al abrir el socket: se reintenta cada 5 s, pero un puerto ocupado
 * para siempre llenaria el log. Se avisa uno de cada 12 (un minuto). */
#define NAV_AVISO_ARRANQUE_CADA 12

static void nav_task(void *arg)
{
    (void)arg;

    struct sockaddr_in bind_addr = {0};
    bind_addr.sin_family      = AF_INET;
    bind_addr.sin_port        = htons(MINI_NAV_UDP_PORT);
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);

    uint32_t fallos_arranque = 0;
    int sock = -1;
    while (sock < 0) {
        sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock < 0) {
            if ((++fallos_arranque % NAV_AVISO_ARRANQUE_CADA) == 1) {
                ESP_LOGE(TAG, "socket() fallo: errno=%d (reintento en 5 s, "
                              "%lu fallos)", errno, (unsigned long)fallos_arranque);
            }
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        if (bind(sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0) {
            if ((++fallos_arranque % NAV_AVISO_ARRANQUE_CADA) == 1) {
                ESP_LOGE(TAG, "bind(:%d) fallo: errno=%d (reintento en 5 s, "
                              "%lu fallos)", MINI_NAV_UDP_PORT, errno,
                         (unsigned long)fallos_arranque);
            }
            close(sock);
            sock = -1;
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
    }

    struct timeval espera = { .tv_sec = NAV_ESPERA_S, .tv_usec = 0 };
    if (setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &espera, sizeof(espera)) < 0) {
        /* Sin esto recvfrom se queda bloqueado para siempre y la tarea no
         * vuelve a comprobar nada. Se avisa, pero se sigue: los paquetes que
         * lleguen se procesan igual. */
        ESP_LOGW(TAG, "setsockopt(SO_RCVTIMEO) fallo: errno=%d", errno);
    }

    ESP_LOGI(TAG, "Escuchando UDP :%d (nav, sizeof(mini_nav_t)=%u)",
             MINI_NAV_UDP_PORT, (unsigned)sizeof(mini_nav_t));

    /* La P4 es el gateway del SoftAP al que estamos asociados (igual que en
     * udp_rx.c): cualquier otro emisor de la red se descarta. */
    const in_addr_t p4_addr = inet_addr("192.168.4.1");

    /* Mas grande que mini_nav_t a proposito: asi un datagrama de mas de 24
     * bytes se ve como "tamano distinto" en vez de quedar truncado a 24 y
     * colarse como si fuera bueno. */
    uint8_t buf[64];
    struct sockaddr_in src;

    for (;;) {
        /* recvfrom SOBREESCRIBE slen con el tamano real del origen: hay que
         * resetearlo en cada vuelta (mismo detalle que udp_rx.c). */
        socklen_t slen = sizeof(src);
        int n = recvfrom(sock, buf, sizeof(buf), 0,
                         (struct sockaddr *)&src, &slen);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                /* Ni un paquete en 2 s: lo normal cuando la P4 arranca o
                 * cuando aun no ha fijado el GPS. Sin ruido en el log. */
                continue;
            }
            if ((++s_malos % NAV_AVISO_CADA) == 1) {
                ESP_LOGW(TAG, "recvfrom errno=%d (%lu descartes)",
                         errno, (unsigned long)s_malos);
            }
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (src.sin_addr.s_addr != p4_addr) {
            if ((++s_malos % NAV_AVISO_CADA) == 1) {
                ESP_LOGW(TAG, "drop: origen %s no es la P4 (%lu descartes)",
                         inet_ntoa(src.sin_addr), (unsigned long)s_malos);
            }
            continue;
        }
        if (n != (int)sizeof(mini_nav_t)) {
            if ((++s_malos % NAV_AVISO_CADA) == 1) {
                ESP_LOGW(TAG, "drop: tam %d != %u (%lu descartes)", n,
                         (unsigned)sizeof(mini_nav_t), (unsigned long)s_malos);
            }
            continue;
        }
        if (buf[0] != MINI_NAV_MAGIC || buf[1] != MINI_NAV_VERSION) {
            if ((++s_malos % NAV_AVISO_CADA) == 1) {
                ESP_LOGW(TAG, "drop: cabecera 0x%02X v%u (esperaba 0x%02X v%u, "
                              "%lu descartes)",
                         (unsigned)buf[0], (unsigned)buf[1],
                         (unsigned)MINI_NAV_MAGIC, (unsigned)MINI_NAV_VERSION,
                         (unsigned long)s_malos);
            }
            continue;
        }

        /* El CRC cubre los 20 bytes anteriores al propio CRC (offset 20, ver
         * los _Static_assert de mini_proto.h). */
        mini_nav_t nav;
        memcpy(&nav, buf, sizeof(nav));
        const uint32_t crc = esp_crc32_le(0, buf, offsetof(mini_nav_t, crc32));
        if (crc != nav.crc32) {
            if ((++s_malos % NAV_AVISO_CADA) == 1) {
                ESP_LOGW(TAG, "drop: crc 0x%08lx != 0x%08lx (%lu descartes)",
                         (unsigned long)nav.crc32, (unsigned long)crc,
                         (unsigned long)s_malos);
            }
            continue;
        }

        if (!s_visto) {
            s_visto = true;
            s_has_antes = nav.has;
            ESP_LOGI(TAG, "primera trama de navegacion (has=%u, %.1f km/h)",
                     (unsigned)nav.has, (double)nav.vel_centi / 100.0);
        } else if (nav.has != s_has_antes) {
            s_has_antes = nav.has;
            ESP_LOGI(TAG, "navegacion: has=%u (rumbo %.1f, %.1f km/h)",
                     (unsigned)nav.has, (double)nav.curso_centi / 100.0,
                     (double)nav.vel_centi / 100.0);
        }

        data_model_update_nav(&nav);
    }
}

void udp_nav_start(void)
{
    /* La llama rx_task tras el primer GOT_IP; la tarea de recepcion solo se
     * crea una vez, pero el guardia deja la funcion segura si alguien la
     * vuelve a llamar (una reconexion, por ejemplo). */
    static bool arrancada;
    if (arrancada) return;
    arrancada = true;

    if (xTaskCreate(nav_task, "udp_nav", NAV_TASK_STACK, NULL,
                    NAV_TASK_PRIO, NULL) != pdPASS) {
        arrancada = false;
        ESP_LOGE(TAG, "xTaskCreate(udp_nav) fallo: SIN rumbo GPS para la brujula");
    }
}
