/* compass.h - Offset de la brujula aprendido con el rumbo GPS de la P4.
 *
 * Envoltorio de main/compass_calculo.c (la cuenta pura, probada en el PC) que
 * anade lo que si es de esta placa: guardar el offset en la NVS, leer el rumbo
 * GPS del modelo de datos y la calidad del BNO055.
 *
 * La calibracion INTERNA del BNO055 no se toca: eso es cosa de tilt.c. Lo de
 * aqui es un offset de RUMBO que se suma despues de leer el sensor, para
 * corregir como va montado. Se aprende circulando (COG del GPS) y se guarda
 * para no tener que volver a aprenderlo en cada arranque.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Carga el offset de la NVS. Si no hay nada guardado, el offset queda
 * invalido y se aprendera en marcha. Rapido: se llama desde el arranque. */
void compass_init(void);

/* Una lectura del BNO055 (grados y calidad del magnetometro 0-3). Si hay
 * enlace GPS con fix, perfil de calibracion cargado y el vehiculo circula,
 * aprende/corrige el offset. Pensada para la tarea de LVGL. */
void compass_procesar(float rumbo_bruto, uint8_t cal);

/* Olvida el offset aprendido, en RAM y en la NVS: la proxima vez se aprende
 * de cero circulando. Lo llama el boton "Calibrar brujula", que borra la
 * calibracion del chip y con ella el rumbo bruto del que salio el offset.
 * Devuelve false si la NVS no dejo borrarlo (el de RAM se olvida igual). */
bool compass_olvidar(void);

/* Rumbo corregido (0..360). Sin offset valido devuelve el bruto. */
float compass_aplicar(float rumbo_bruto);

/* Para diagnostico y para el log: offset en centesimas de grado y si vale. */
int16_t compass_offset_centi(void);
bool    compass_valido(void);

#ifdef __cplusplus
}
#endif
