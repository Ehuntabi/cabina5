/* udp_nav.h - Receptor del canal de navegacion de la P4 (rumbo GPS).
 *
 * Va aparte de udp_rx.c (telemetria de 4242) para no tocar aquel protocolo:
 * es un mensaje fijo de 24 bytes en su propio puerto, 4244, y solo lo usa la
 * correccion del offset de la brujula (compass.c).
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Arranca la tarea que escucha el puerto 4244. Se llama UNA vez, desde
 * rx_task, cuando ya hay IP. Idempotente por si alguien la llama dos veces. */
void udp_nav_start(void);

#ifdef __cplusplus
}
#endif
