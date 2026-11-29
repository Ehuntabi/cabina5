/* udp_rx.h - Receiver UDP de 35cabina.
 *
 * Configura el ESP32-S3 como STA, se asocia al SoftAP de la P4 y escucha
 * paquetes UDP broadcast en MINI_PROTO_UDP_PORT con el payload mini_msg_t.
 *
 * SSID/password se guardan en NVS (cambiables desde Ajustes sin
 * reflashear); wifi_credentials.h (no versionado, ver
 * wifi_credentials.h.example y .gitignore) solo es el valor de fabrica
 * del primer arranque.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void udp_rx_start(void);

/* Estado del enlace con la P4, para pintarlo en la pantalla de informacion.
 * Ver el comentario en udp_rx.c (30-sep-2026). */
void udp_rx_enlace(char *ssid, size_t ssid_len, bool *asociado,
                   int *rssi_dbm, int *seg_sin_datos);

/* A6-04 (auditoria del 29-nov-2026): la version de telemetria de la ULTIMA
 * trama DESCARTADA por no ser de este protocolo (0 = no se ha descartado
 * ninguna desde que arranco). Es el aviso que pedia H-31: "la P4 habla otro
 * idioma: hay que regrabar una de las dos" se puede pintar en pantalla con
 * esto, en vez de vivir solo en el log. Se limpia al llegar una trama buena. */
uint8_t udp_rx_version_descartada(void);

/* A6-04: la version que declara la P4 en su ultima trama BUENA (0 = todavia
 * ninguna). Con una P4 v5 (anterior a la 6) los contadores del viaje se
 * muestran como "--" (ver data_model.c, H-26). */
uint8_t udp_rx_p4_version(void);

/* Copia las credenciales actuales (para prefijar la pantalla de Ajustes). */
void udp_rx_get_credentials(char *ssid_out, size_t ssid_len, char *pass_out, size_t pass_len);

/* Guarda nuevas credenciales en NVS y fuerza una reconexion inmediata.
 * Devuelve false si no se pudieron guardar en NVS: entonces el cambio solo
 * dura hasta el proximo apagado (quien lo llame debe avisar de ello). */
bool udp_rx_set_credentials(const char *ssid, const char *pass);

#ifdef __cplusplus
}
#endif
