/* view_inclinacion.c - Nivel de burbuja y brujula para aparcar (Fase 3).
 *
 * Burbuja clasica: un circulo pequeno que se desplaza dentro de un circulo
 * grande segun pitch/roll -- no hace falta ningun asset de imagen (no hay
 * pipeline de conversion PNG->LVGL en este entorno), son solo lv_obj
 * circulares con lv_obj_align + offset en pixeles. Color verde/ambar/rojo
 * segun cuanto se aleja de nivel, igual que el resto de la app.
 *
 * ESTA PANTALLA SE REHIZO EL 8-OCT-2026 para los 800x480 REALES de la placa
 * (antes dibujaba en los 480x320 logicos de la UI heredada, ver estilos.h):
 * las dos lecturas pasaron a dos filas con su etiqueta y su cifra grande.
 *
 * ── EL REPARTO DE AHORA (10-nov-2026, SEGUNDA VUELTA) ──────────────────────
 *
 * La pantalla se rehizo en dos zonas (commit anterior): banda de rotulos de
 * 36 px con "INCLINACION" y "ORIENTACION", raya de 2 px en x=400 y dos zonas
 * iguales de 380x432. El dueno, con esa foto delante, pidio dos cosas mas: "se
 * puede agrandar el grafico de nivel aprovechando bien el espacio vertical y
 * centrar en vertical la brujula". Las dos zonas y la raya se quedan; lo que
 * cambia es el reparto del ALTO de cada una. Las dos suman 432 clavados:
 *
 *   IZQUIERDA ...... 312 + 8 + 60 + 4 + 48 = 432
 *     nivel 312 (radio 156; antes 264) ......... 0..312
 *     aire ..................................... 312..320
 *     lecturas 60 (dos columnas de 120x60) ..... 320..380
 *     aire ..................................... 380..384
 *     pie 48 (boton 200x48 + "NIVELADA") ....... 384..432
 *
 *     Para que el nivel gane esos 48 px hay que juntar en UNA fila las dos
 *     cosas que antes iban una debajo de otra: "NIVELADA" (letra de 30, 37 de
 *     alto) y el boton. Van al pie: el boton a la derecha, PEGADO A LA RAYA
 *     (asi su respuesta, que cae al otro lado, sigue estando al lado de donde
 *     se pulsa) y "NIVELADA" a su izquierda, en la misma fila. El boton baja
 *     de 300 a 200 de ancho: "Calibrar nivel" mide 161 en letra 26, quedan
 *     ~20 px de relleno por lado y el blanco tactil (200x48) sigue sobrado;
 *     200 + 151 de "NIVELADA" + 29 de hueco = 380 justos. El boton acaba a 8
 *     de la raya, igual que antes.
 *
 *   DERECHA ........ 16 + 320 + 16 + 22 + 18 + 33 + 7 = 432
 *     aire ..................................... 0..16
 *     bloque brujula (264) + 8 + rumbo (48) .... 16..336
 *     aire ..................................... 336..352
 *     aviso de calibracion (18 de letra, 22) ... 352..374
 *     aire ..................................... 374..392
 *     estado del boton (26 de letra, 33) ....... 392..425
 *     pie ..................................... 425..432
 *
 *     La brujula NO cambia de tamano (264; el dueno solo pedia centrarla). Lo
 *     que cambia es que el BLOQUE (brujula + rumbo = 320) se centra en el
 *     hueco que le dejan el aviso y el estado: 16 de aire arriba y otros 16
 *     hasta el aviso. Antes el bloque iba pegado al techo de la zona (y=0) con
 *     el aviso a 4 px del rumbo y un hueco muerto de 84 px al pie: por eso se
 *     veia alto. El aviso se queda con el instrumento (dentro del mismo
 *     contenedor: si no hay brujula desaparece con ella) y la linea de estado
 *     del boton se queda al pie, a la altura del boton, como estaba.
 *
 * Los dos instrumentos ya NO miden lo mismo (312 el nivel, 264 la brujula): el
 * dueno manda el nivel al centro de la pantalla y lo que pedia era agrandarlo.
 *
 * TODO SE COLOCA CON lv_obj_align Y MEDIDAS DE LA REJILLA DE 4, no con flex:
 * cuando falta el sensor se esconden las dos lecturas y el aviso ocupa su
 * hueco, y el resto de la pantalla NO se mueve (con flex, "NIVELADA" y el
 * boton saltarian de sitio al desaparecer una fila).
 */
#include "net/ota_rx.h"
#include "view_inclinacion.h"
#include "ui/ui_style.h"   /* la paleta, en un solo sitio */
#include "estilos.h"
#include "esp_log.h"   /* DIAGNOSTICO: el volcado del arbol */
#include "../tilt.h"
#include "../compass.h"   /* offset de brujula aprendido con el rumbo GPS */
#include "confirm_screen.h"   /* el cartel "Calibrar la brujula?" */
#include <stdio.h>
#include <math.h>
#include <stdlib.h>   /* abs() de la zona muerta */

/* El borde son 6 grados, que es lo que aguanta un frigo de absorcion de morro a
 * cola segun la especificacion de Dometic (3 de lado a lado). Empezo en 15, con
 * lo que todo lo util quedaba en el primer cuarto del circulo y la bola apenas
 * se movia. */
/* 156 de radio = 312 px de dial (eran 264). Es lo que cierra la zona izquierda
 * de 432 px ahora que "NIVELADA" y el boton comparten fila: 312 del dial + 8 +
 * 60 de las dos lecturas en columna + 4 + 48 del pie = 432, justo el alto de la
 * zona (ver el reparto entero arriba y en view_inclinacion_create). Antes 132:
 * el dueno pidio "agrandar el grafico aprovechando el espacio vertical", y la
 * fila que se gana al juntar "NIVELADA" con el boton son estos 48 px. Con 160
 * (320 de dial) el pie se saldria 4 px. */
#define LEVEL_RADIUS    156
/* 18 y no 14: en un dial de 312 la bola de 14 se pierde (y el recorrido hasta
 * el borde es de 138 px, que tambien la haria pequena). */
#define BUBBLE_RADIUS   18   /* px, burbuja */
#define MAX_DEG_SHOWN   6.0f  /* a partir de esto la burbuja se pega al borde */

/* Por debajo de esto se da por nivelada.
 *
 * Empezo en 0,5 y era irreal: medio centimetro por metro, mas fino que la
 * precision del propio montaje del sensor, y no lo pide ni el frigo ni la
 * espalda. Los numeros de verdad (Dometic, referencia del sector): un frigo de
 * absorcion aguanta 3 grados de lado a lado y 6 de morro a cola, y avisan de no
 * dejarlo desnivelado mas de 1-2 horas funcionando, porque el amoniaco
 * cristaliza y taponaria el circuito. Para dormir, la pendiente se empieza a
 * notar sobre 1-2 grados.
 *
 * Asi que 1 grado para el verde: comodo para dormir y de sobra para el frigo.
 * Decision del usuario (21-ago-2026). */
#define NIVELADO_DEG    1.0f

/* Anillos de referencia rotulados. Sin ellos la bola te dice hacia donde, pero
 * no CUANTO: habia que bajar la vista al texto para enterarse.
 *
 * Van en SEMAFORO, de dentro afuera, y la bola toma el color del anillo en el
 * que esta: asi el color solo ya dice si vas bien, sin comparar posiciones ni
 * leer los numeros. */
/* Lo que aguanta un frigo de absorcion NO es igual en los dos ejes (Dometic):
 * 3 grados de lado a lado y 6 de morro a cola, porque va montado de costado.
 * Asi que la zona aceptable es un OVALO, no un circulo: estrecho en balanceo y
 * alto en cabeceo. Dibujarla redonda seria mentir por los dos lados a la vez --
 * te asustaria de mas cabeceando y de menos balanceando. */
#define AMBAR_ROLL_DEG    3.0f   /* lado a lado */
#define AMBAR_PITCH_DEG   6.0f   /* morro a cola */

#define COL_NIVEL   UI_COLOR_GREEN_HEX   /* verde - nivelada, hasta 1 grado */
#define COL_CASI    UI_COLOR_YELLOW_HEX   /* ambar - hasta 3, el limite del frigo */
#define COL_MAL     UI_COLOR_RED_HEX   /* rojo  - mas de 3 */

/* Radio en pixeles de una inclinacion dada. */
#define RADIO_DE(grados) ((int)(((grados) / MAX_DEG_SHOWN) * LEVEL_RADIUS))

/* ── El reparto de la pantalla (ver la cabecera del fichero) ─────────────────
 *
 * 12 de margen + 380 + 16 de hueco + 380 + 12 = 800 de ancho; y 36 de banda de
 * rotulos + 432 de zona + 12 de margen de abajo = 480 de alto. Los dos numeros
 * que mandan son ZONA_ANCHO y ZONA_ALTO: si cambian, las dos zonas cambian a la
 * vez y la pantalla sigue cuadrada. */
#define MARGEN_PAGINA   12
#define ZONA_ANCHO      380
#define ZONA_ALTO       432
#define ZONA_Y          36
#define ZONA_HUECO      16
/* La banda de los dos rotulos: empiezan a 8 del borde y la letra de 18 mide 22
 * de alto, asi que la zona puede empezar en 36 sin pisarlos. */
#define ROTULO_Y        8

/* El PIE de la zona izquierda: el boton y "NIVELADA" en la MISMA fila de 48
 * (384 + 48 = 432, el alto de la zona). Antes "NIVELADA" tenia linea propia
 * (37 px) justo encima del boton; juntarlos es lo que le da al dial los 48 px
 * que gana. El boton, de 200 de ancho y pegado a la raya: 200 + 151 de
 * "NIVELADA" en letra 30 + 29 de hueco = 380, el ancho de la zona justo. */
#define PIE_Y           384
#define BOTON_ANCHO     200
#define BOTON_ALTO      48
/* (48 del boton - 37 de la letra) / 2 = 5,5; a la rejilla, 4: la palabra queda
 * 2 px por encima del centro optico del boton, que no se nota al lado. */
#define NIVELADA_Y      388

/* El bloque de la brujula en su zona (ver el reparto de la cabecera):
 * brujula 264 + 8 + rumbo 48 = 320, centrado en el hueco que dejan el aviso y
 * el estado (16 de aire arriba, otros 16 hasta el aviso). */
#define BRUJULA_Y       16
#define BRUJULA_AVISO_Y 336      /* dentro del contenedor: 16 + 336 = 352 */

/* El aro de la brujula: 264 px (132 de radio). Ya NO es el mismo diametro que
 * el nivel: el dueno pidio agrandar el nivel y centrar la brujula, no
 * agrandarla, y la brujula no tiene un 6.0 grados que cuanto mas grande mejor.
 * La rosa (N/E/S/O) va a 104 del centro: la letra (33 de alto) queda a 7 px del
 * borde interior del aro. La aguja escala con el aro (ver brujula_draw_cb). */
#define BRUJULA_DIAM    264
#define BRUJULA_CARDINAL_OFF  104

static lv_obj_t *s_circle;
static lv_obj_t *s_bubble;
static lv_obj_t *s_label_status;
/* Momento (lv_tick_get) en que se escribio el mensaje FINAL que hay ahora en la
 * etiqueta de estado; 0 = no hay ninguno pendiente de borrar. Se usa en
 * status_final() y en refresh_cb(). */
static uint32_t s_status_ms;
static lv_obj_t *s_label_nivel;   /* "NIVELADA", aparte del estado */
static lv_timer_t *s_timer;
/* Las dos lecturas, cada una con su cifra. Ver el reparto en
 * view_inclinacion_create(). */
static lv_obj_t *s_row_pitch;     /* "CABECEO"  + cifra */
static lv_obj_t *s_row_roll;      /* "BALANCEO" + cifra */
static lv_obj_t *s_val_pitch;
static lv_obj_t *s_val_roll;
static lv_obj_t *s_sin_sensor;    /* el aviso, en su sitio */
static lv_obj_t *s_calib_btn;     /* "Calibrar nivel" (el cero del nivel) */
/* "Calibrar brujula" (23-nov-2026): reinicia la calibracion del BNO055. Solo se
 * enseña si el sensor tiene brujula, y se esconde con ella. */
static lv_obj_t *s_cal_brujula_btn;
/* Cierto desde que se pulsa hasta que la brujula vuelve a estar calibrada y
 * GUARDADA: es lo que convierte el aviso del instrumento en un mensaje final
 * ("Brujula calibrada") en la linea de estado. */
static bool s_esperando_brujula;

/* Rumbo actual en grados (lo pinta brujula_draw_cb). */
static int s_rumbo_deg;

/* Dibuja la aguja: dos triangulos (norte rojo, sur claro) girados al rumbo.
 * Se dibuja en el evento del aro, asi que queda por debajo de las letras. */
static void brujula_draw_cb(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_target(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    if (!layer) return;

    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    int cx = (a.x1 + a.x2) / 2;
    int cy = (a.y1 + a.y2) / 2;

    /* La aguja escala con el aro: 104 de centro a punta (eran 60 con el aro de
     * 150 y 88 con el de 224) y 14 de media base, la misma proporcion. El
     * dibujo es el mismo triangulo; solo cambia el tamano para que no se quede
     * pequena dentro del aro nuevo. La punta norte se funde con la N roja,
     * igual que antes. */
    const int LARGO = 104;  /* de centro a punta */
    const int ANCHO = 14;   /* media anchura en la base */
    float rad = (float)s_rumbo_deg * 3.14159265f / 180.0f;
    float sn = sinf(rad), cs = cosf(rad);

    /* gira un punto del plano de la aguja (x derecha, y abajo) */
    #define PT(px, py) ((lv_point_precise_t){ \
        (lv_value_precise_t)(cx + (px) * cs - (py) * sn), \
        (lv_value_precise_t)(cy + (px) * sn + (py) * cs) })

    lv_draw_triangle_dsc_t t;
    lv_draw_triangle_dsc_init(&t);

    /* NORTE: rojo, punta arriba */
    t.bg_color = UI_COLOR_RED;
    t.bg_opa = LV_OPA_COVER;
    t.p[0] = PT(0, -LARGO);
    t.p[1] = PT(-ANCHO, 0);
    t.p[2] = PT(ANCHO, 0);
    lv_draw_triangle(layer, &t);

    /* SUR: claro, punta abajo */
    t.bg_color = UI_COLOR_TEXT_SOFT;
    t.p[0] = PT(0, LARGO);
    t.p[1] = PT(-ANCHO, 0);
    t.p[2] = PT(ANCHO, 0);
    lv_draw_triangle(layer, &t);

    #undef PT
}

/* Puntos cardinales de la brujula (N, NE, E...). */
static const char *cardinal_de(float deg)
{
    static const char *n[8] = {"N", "NE", "E", "SE", "S", "SO", "O", "NO"};
    int i = (int)((deg + 22.5f) / 45.0f) % 8;
    if (i < 0) i += 8;
    return n[i];
}

/* Brujula (solo si el sensor es un BNO055: el ADXL345 no tiene magnetometro) */
static lv_obj_t *s_brujula, *s_rumbo, *s_rumbo_cal, *s_rosa;
static int       s_rumbo_pintado = -1;

/* El color mira cada eje con SU vara, igual que el ovalo que se dibuja. */
static lv_color_t color_for_level(float pitch, float roll)
{
    float ap = fabsf(pitch), ar = fabsf(roll);
    if (ap <= NIVELADO_DEG && ar <= NIVELADO_DEG) return lv_color_hex(COL_NIVEL);
    if (ap <= AMBAR_PITCH_DEG && ar <= AMBAR_ROLL_DEG) return lv_color_hex(COL_CASI);
    return lv_color_hex(COL_MAL);
}

/* Zona aceptable, en forma de ovalo. LVGL no dibuja elipses, pero un rectangulo
 * con el radio al maximo da una "pastilla" -- semicirculos arriba y abajo con
 * los lados rectos -- que a estas proporciones se lee igual de bien.
 *
 * EL ALTO VA RECORTADO 12 px (no 4): a 6 grados el ovalo pediria el radio
 * entero del dial, y el dial tiene 4 px de borde, asi que con -4 el trazo
 * caia 2 px ENCIMA del aro rojo (se veia el ambar cruzando el borde, como
 * colgando). Con -12 se queda a 150 del centro, 2 px dentro del borde interior
 * (152) y sin pisarlo. */
static void make_ovalo(lv_obj_t *padre)
{
    lv_obj_t *o = lv_obj_create(padre);
    lv_obj_set_size(o, RADIO_DE(AMBAR_ROLL_DEG) * 2,
                       RADIO_DE(AMBAR_PITCH_DEG) * 2 - 12);
    lv_obj_set_style_radius(o, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(o, 2, 0);
    lv_obj_set_style_border_color(o, lv_color_hex(COL_CASI), 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_center(o);
}

/* Un anillo de referencia: circulo hueco con el borde fino. Se crean ANTES que
 * la burbuja para que esta quede por encima. */
static void make_anillo(lv_obj_t *padre, int radio, uint32_t color, int grosor)
{
    lv_obj_t *a = lv_obj_create(padre);
    lv_obj_set_size(a, radio * 2, radio * 2);
    lv_obj_set_style_radius(a, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(a, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(a, grosor, 0);
    lv_obj_set_style_border_color(a, lv_color_hex(color), 0);
    lv_obj_set_style_pad_all(a, 0, 0);
    lv_obj_clear_flag(a, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_center(a);
}

/* Rotulo del anillo, sobre el eje horizontal y justo debajo de la linea: ahi no
 * pisa ni la cruz ni el recorrido vertical de la bola. */
static void make_rotulo_anillo(lv_obj_t *padre, int radio, const char *txt,
                                uint32_t color)
{
    lv_obj_t *l = lv_label_create(padre);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_style_text_font(l, &FUENTE_NORMAL, 0);
    /* El rotulo va SOBRE EL ANILLO, pero MAS hacia dentro de lo que estaba: a
     * radio-16 caia justo en el recorrido de la bola y con balanceo +3,0 se
     * comia el "3" y con +6,0 el "6°" (visto en los renders del arbitraje del
     * 10-nov-2026). La bola llega como mucho a 132 del centro con 18 de radio,
     * asi que el rotulo se mete 40 px hacia dentro y queda libre. */
    lv_obj_align(l, LV_ALIGN_CENTER, radio - 40, 12);
}

/* CUANTO SE QUEDA A LA VISTA UN MENSAJE FINAL (arbitraje del 10-nov-2026).
 * Antes, "Calibrado" o "No he podido guardarlo" se borraban en el tick
 * siguiente del refresco (200 ms), asi que el usuario casi no llegaba a
 * leerlos. Ahora cada mensaje FINAL se queda 2 s y luego se borra solo: el
 * refresco solo mira la marca de tiempo, nunca el texto.
 *
 * "Calibrando..." NO pasa por aqui: dura lo que dure la calibracion (que
 * bloquea esta misma tarea, ver calib_btn_cb), y un limite de tiempo lo
 * borraria mientras aun esta midiendo. */
#define STATUS_VISIBLE_MS  2000

/* Escribe un mensaje FINAL en la etiqueta de estado y arranca su cuenta atras.
 * Es la unica forma de escribir los finales: si se hiciera con lv_label_set_text
 * a pelo, el refresco de 200 ms no sabria que hay algo que conservar. */
static void status_final(const char *txt)
{
    lv_label_set_text(s_label_status, txt);
    /* El 0 esta reservado para "no hay mensaje pendiente", asi que un tick 0
     * (recien arrancada la placa) se guarda como 1; lv_tick_elaps() ya cuenta
     * bien el desbordamiento de los 32 bits. */
    s_status_ms = lv_tick_get();
    if (s_status_ms == 0) s_status_ms = 1;
}

static void calib_btn_cb(lv_event_t *e)
{
    (void)e;
    lv_label_set_text(s_label_status, "Calibrando...");
    /* Sin cuenta atras: "Calibrando..." tiene que verse hasta que termine la
     * calibracion. El 0 cancela ademas el mensaje final de una pulsacion
     * anterior, que si no seguiria contando por detras. */
    s_status_ms = 0;
    /* Este callback corre en la propia tarea de LVGL: sin forzar el
     * repintado aqui, "Calibrando..." se quedaba en el arbol de objetos
     * pero nunca llegaba a pintarse en pantalla -- tilt_calibrate() bloquea
     * esa MISMA tarea ~0.5s (20 muestras x 20ms, ver tilt.c) antes de que
     * el bucle de LVGL pueda volver a hacer flush. lv_refr_now() dibuja YA
     * lo pendiente (aqui, esta etiqueta) sin esperar al siguiente ciclo.
     * Detectado por el usuario el 09-sep-2026. */
    lv_refr_now(NULL);
    bool ok = tilt_calibrate();   /* bloquea ~0.5s (ver tilt.h) */
    /* El final, con su cuenta atras: se queda 2 s a la vista (ver
     * STATUS_VISIBLE_MS) en vez de desaparecer en el tick siguiente. */
    status_final(ok ? "Calibrado" : "No he podido guardarlo");
}

/* ── CALIBRAR LA BRUJULA (23-nov-2026) ────────────────────────────────────
 *
 * Pide confirmacion porque lo que hace es BORRAR la calibracion guardada: un
 * roce no puede dejar la brujula pidiendo que gires la pantalla hasta que la
 * gires de verdad. El trabajo (borrar el perfil de la NVS y reiniciar el chip)
 * lo hace tilt.c en su propia tarea; aqui solo se pide y se cuenta el
 * resultado. El barrido de 200 ms de refresh_cb es el que, al final, canta
 * "Brujula calibrada" cuando vuelve a haber perfil guardado.
 *
 * DESDE EL 08-DIC-2026 TAMBIEN OLVIDA EL OFFSET DEL GPS. El rumbo con el que
 * se aprendio salio del perfil que ahora se borra: al calibrar de nuevo el
 * chip puede dar otro rumbo bruto, y el offset viejo ya no le corresponde. Se
 * olvida solo si el reinicio ha ido bien, y se vuelve a aprender circulando. */
static void calib_brujula_hecho(void *ud)
{
    (void)ud;
    if (!tilt_brujula_recalibrar()) {
        status_final("No he podido reiniciarla");
        return;
    }
    (void)compass_olvidar();   /* el aviso de la NVS lo da compass.c */
    s_esperando_brujula = true;
    /* Sin cuenta atras: este mensaje tiene que seguir a la vista mientras se
     * gira la pantalla. Lo sustituye el mensaje final cuando acabe. */
    lv_label_set_text(s_label_status, "Girala en las tres direcciones");
    s_status_ms = 0;
}

static void calib_brujula_cb(lv_event_t *e)
{
    (void)e;
    confirm_screen_open("Calibrar la brujula?",
                        "Se borran calibracion y desvio. Gira la pantalla.",
                        UI_COLOR_YELLOW_HEX, "Si, calibrar", "Cancelar",
                        calib_brujula_hecho, NULL);
}

/* Lo ultimo PINTADO, para no repintar por un resto de ruido. Ver la zona muerta
 * en refresh_cb(). */
/* 7 px y no 5: con 5 el usuario, viendolo en la placa, pidio apretar mas
 * (24-ago-2026). Con el dial de radio 156 son 0,30 grados (7 / (138 px de
 * recorrido) * 6), por debajo del circulo verde de 1 grado que marca
 * "nivelada": no se come informacion. */
#define BOLA_ZONA_MUERTA_PX  7
#define TEXTO_HISTERESIS_DEG 0.08f

static int   s_bola_x, s_bola_y;
static bool  s_bola_pintada;
static float s_pitch_escrito, s_roll_escrito;
static bool  s_texto_escrito;

static void refresh_cb(lv_timer_t *t)
{
    /* Ni el nivel mientras se graba la flash (ver ota_rx_grabando). */
    if (ota_rx_grabando()) return;

    (void)t;
    if (!tilt_is_present()) {
        lv_obj_add_flag(s_bubble, LV_OBJ_FLAG_HIDDEN);
        s_bola_pintada  = false;   /* al volver, que se coloque sin zona muerta */
        s_texto_escrito = false;
        lv_label_set_text(s_label_nivel, "");
        /* Sin sensor no hay cifras que enseñar: se esconden las dos lecturas y
         * en su hueco va el aviso. Antes se ponia "--" en las cifras y el aviso
         * debajo, con lo que la pantalla parecia decir que estas a nivel. */
        lv_obj_add_flag(s_row_pitch, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_row_roll, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(s_sin_sensor, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(s_label_status, "");
        s_status_ms = 0;   /* sin sensor no queda ningun mensaje que conservar */
        if (s_brujula) lv_obj_add_flag(s_brujula, LV_OBJ_FLAG_HIDDEN);
        if (s_cal_brujula_btn) lv_obj_add_flag(s_cal_brujula_btn, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_clear_flag(s_row_pitch, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_row_roll, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_sin_sensor, LV_OBJ_FLAG_HIDDEN);

    float pitch, roll;
    if (!tilt_get(&pitch, &roll)) {
        lv_label_set_text(s_label_nivel, "");
        /* Error persistente: al reescribirlo cada 200 ms la cuenta atras se
         * reinicia sola, asi que se queda mientras dure el fallo y desaparece
         * 2 s despues de la ultima lectura mala. */
        status_final("Error de lectura I2C");
        return;
    }
    lv_obj_clear_flag(s_bubble, LV_OBJ_FLAG_HIDDEN);

    /* MEDIDA EN EL BANCO (22-nov-2026). "El nivel no va fino" es una queja que
     * no se puede arreglar a ciegas: hace falta saber si tiembla, si esta
     * desviado o si el que no esta calibrado es el acelerometro. Una linea cada
     * 2 s, y SOLO mientras esta pantalla esta delante (la pinta su temporizador,
     * que se salta si no lo esta): en marcha no ensucia el log. */
    {
        static uint32_t s_log_tick;
        uint32_t ahora = lv_tick_get();
        if (s_log_tick == 0 || (ahora - s_log_tick) >= 2000) {
            s_log_tick = ahora ? ahora : 1;
            float hd = 0;
            uint8_t cal = 0, m = 0, a = 0, g = 0, sy = 0;
            bool h_ok = tilt_get_heading(&hd, &cal);
            bool c_ok = tilt_cal_get(&m, &a, &g, &sy);
            /* El rumbo ya viene en sentido de brujula (tilt_get_heading hace la
             * conversion del BNO055 desde el 13-dic-2026); al lado, el
             * corregido y el offset que se esta aplicando, para poder seguir
             * lo que aprende sin mirar la NVS. */
            float hd_corr = compass_aplicar(hd);
            ESP_LOGI("diag", "nivel: pitch=%+.2f roll=%+.2f | rumbo=%.1f "
                             "corr=%.1f off=%+.2f (%d, cal=%u) | calib m=%u "
                             "a=%u g=%u s=%u (%d)",
                     pitch, roll, hd, hd_corr,
                     (float)compass_offset_centi() / 100.0f,
                     (int)h_ok, (unsigned)cal,
                     (unsigned)m, (unsigned)a, (unsigned)g, (unsigned)sy, (int)c_ok);
        }
    }

    float cr = roll  >  MAX_DEG_SHOWN ?  MAX_DEG_SHOWN : (roll  < -MAX_DEG_SHOWN ? -MAX_DEG_SHOWN : roll);
    float cp = pitch >  MAX_DEG_SHOWN ?  MAX_DEG_SHOWN : (pitch < -MAX_DEG_SHOWN ? -MAX_DEG_SHOWN : pitch);
    /* La bola rueda al lado BAJO, como una canica: donde este la bola, ahi va la
     * rampa. Asi no hay que traducir nada mentalmente al nivelar.
     *
     * El balanceo ya salia asi, pero el cabeceo iba al reves (levantabas el
     * morro y la bola se iba hacia delante, o sea al lado ALTO): las dos
     * formulas de tilt.c no llevan el mismo signo, una tiene el menos y la otra
     * no. Se corrige AQUI, en el dibujo, y no en tilt.c a proposito: alli
     * cambiaria tambien el signo del angulo que se escribe debajo ("Cabeceo
     * +2.3") y el de la calibracion ya guardada en NVS, que no tienen nada de
     * malo. */
    int off_x = (int)((cr / MAX_DEG_SHOWN) * (LEVEL_RADIUS - BUBBLE_RADIUS));
    int off_y = -(int)((cp / MAX_DEG_SHOWN) * (LEVEL_RADIUS - BUBBLE_RADIUS));
    /* LA BOLA NO SE SALE DEL DIAL (10-nov-2026; es el "punto rosa" de la foto).
     * El desplazamiento se hacia eje a eje, cada uno con su tope, asi que en
     * diagonal la distancia podia pasar del radio util: con cabeceo -5.3 y
     * balanceo -14.2 los dos ejes se iban al tope (114 px) y el vector medía
     * 161 px con el dial de radio 132 -- la bola, de 36 y pintada en ROJO
     * (0xFF4444, que sobre el fondo casi negro se lee rosa), salia colgando por
     * la esquina. Aqui se recorta el VECTOR (no cada eje): su longitud no pasa
     * nunca del radio util, asi que el tope es un circulo dentro del dial, que
     * es lo que se espera de una burbuja. */
    {
        /* Radio interior del dial (156 - 4 de borde) menos la bola y 2 px de
         * aire: 132. Con el -4 de antes la bola quedaba TANGENTE al borde
         * interior y en el render se veia pegada al aro. */
        const int radio_util = LEVEL_RADIUS - 4 - BUBBLE_RADIUS - 2;
        int d2 = off_x * off_x + off_y * off_y;
        if (d2 > radio_util * radio_util) {
            float k = (float)radio_util / sqrtf((float)d2);
            off_x = (int)((float)off_x * k);
            off_y = (int)((float)off_y * k);
        }
    }
    /* ZONA MUERTA. El filtro de tilt.c quita casi todo el ruido, pero lo que
     * queda basta para que la bola no pare: el dial reparte 6 grados en 138 px
     * (156 - 18 de la bola), asi que UNA centesima de grado ya es 0,23 px y
     * cualquier resto mueve el dibujo. Aqui se corta por lo sano: la bola no se
     * pinta en otro sitio hasta que el sitio nuevo esta a BOLA_ZONA_MUERTA_PX
     * o mas.
     *
     * Y cuando se mueve va al sitio EXACTO, no a saltos de ese tamano: la zona
     * muerta decide CUANDO se redibuja, no donde. */
    if (!s_bola_pintada ||
        abs(off_x - s_bola_x) >= BOLA_ZONA_MUERTA_PX ||
        abs(off_y - s_bola_y) >= BOLA_ZONA_MUERTA_PX) {
        s_bola_x = off_x;
        s_bola_y = off_y;
        s_bola_pintada = true;
        lv_obj_align(s_bubble, LV_ALIGN_CENTER, off_x, off_y);
    }

    /* ── Brujula ────────────────────────────────────────────────────────
     * Solo si el sensor la tiene (BNO055). El rumbo es un entero de grados:
     * con la aguja no hace falta decimales y asi no hay temblor de texto. */
    {
        float rumbo = 0.0f;
        uint8_t cal = 0;
        if (tilt_get_heading(&rumbo, &cal)) {
            /* Aprende/corrige el offset con el rumbo GPS de la P4 y pinta el
             * corregido. La calibracion INTERNA del BNO055 no se toca: esto es
             * un offset de montaje que se suma despues (ver compass.h). */
            compass_procesar(rumbo, cal);
            const float rumbo_corr = compass_aplicar(rumbo);

            lv_obj_clear_flag(s_brujula, LV_OBJ_FLAG_HIDDEN);
            if (s_cal_brujula_btn) lv_obj_clear_flag(s_cal_brujula_btn, LV_OBJ_FLAG_HIDDEN);
            int r = (int)(rumbo_corr + 0.5f) % 360;
            if (r != s_rumbo_pintado) {
                s_rumbo_pintado = r;
                /* LVGL gira en decimas de grado: 3600 = vuelta completa. */
                /* la aguja se DIBUJA: basta cambiar el angulo y repintar */
                s_rumbo_deg = r;
                if (s_rosa) lv_obj_invalidate(s_rosa);
                char txt[16];
                snprintf(txt, sizeof txt, "%d\xC2\xB0 %s", r, cardinal_de(rumbo_corr));
                lv_label_set_text(s_rumbo, txt);
            }
            /* ¿ESTA CALIBRADA? (22-nov-2026) La señal buena es TENER PERFIL
             * guardado y aplicado: con el cargado, el rumbo es absoluto aunque el
             * chip deje el contador del magnetometro a 0, y aunque `sys` caiga a
             * 0 (pasa en cuanto la tarea de guardado pasa por CONFIG para leer el
             * perfil: la fusion se reinicia y sin movimiento no vuelve). Con
             * `sys` la pantalla decia "gira el sensor" TODA la noche con el rumbo
             * bueno (medido: 106,2 grados fijos, 22-nov). Si no hay perfil, se
             * pide girar, que es cuando de verdad hace falta. */
            uint8_t m = 0, ac = 0, gy = 0, sy = 0;
            tilt_cal_get(&m, &ac, &gy, &sy);
            bool ok = tilt_tiene_perfil() || m >= 3;
            static bool s_cal_ok_antes = false;
            if (ok != s_cal_ok_antes) {
                s_cal_ok_antes = ok;
                ESP_LOGI("diag", "brujula: %s (m=%u a=%u g=%u s=%u, perfil=%d)",
                         ok ? "calibrada" : "sin calibrar, gira el sensor",
                         (unsigned)m, (unsigned)ac, (unsigned)gy, (unsigned)sy,
                         (int)tilt_tiene_perfil());
            }
            lv_obj_set_style_text_color(s_rumbo, ok ? UI_COLOR_TEXT : UI_COLOR_YELLOW, 0);
            char c[32];
            snprintf(c, sizeof c, ok ? "brujula calibrada" : "gira el sensor (cal %u/3)",
                     (unsigned)m);
            lv_label_set_text(s_rumbo_cal, c);
            lv_obj_set_style_text_color(s_rumbo_cal, ok ? UI_COLOR_TEXT_DIM : UI_COLOR_YELLOW, 0);

            /* FIN DEL RECALIBRADO (23-nov-2026): se avisa cuando vuelve a haber
             * perfil guardado Y el magnetometro esta a 3/3. Se mira aqui y no
             * en la tarea de guardado porque esa no sabe que pantalla se ve. */
            if (s_esperando_brujula && ok && m >= 3) {
                s_esperando_brujula = false;
                status_final("Brujula calibrada");
            }
        } else {
            lv_obj_add_flag(s_brujula, LV_OBJ_FLAG_HIDDEN);
            if (s_cal_brujula_btn) lv_obj_add_flag(s_cal_brujula_btn, LV_OBJ_FLAG_HIDDEN);
        }
    }

    lv_color_t col = color_for_level(pitch, roll);
    lv_obj_set_style_bg_color(s_bubble, col, 0);

    /* Que este nivelada se dice ADEMAS con palabras: el color solo no vale si
     * lo miras de reojo desde fuera del vehiculo, colocando las rampas. */
    /* En su propia linea y no en la de estado: esa la usa el boton de calibrar
     * ("Calibrando...", "Calibrado") y el refresco de 200 ms se la comeria. */
    lv_label_set_text(s_label_nivel,
                      (fabsf(pitch) <= NIVELADO_DEG && fabsf(roll) <= NIVELADO_DEG)
                      ? "NIVELADA" : "");

    /* Los numeros, con la misma idea: sin esto la ultima cifra bailaba sola
     * cuando el valor caia justo entre dos decimas. */
    if (!s_texto_escrito ||
        fabsf(pitch - s_pitch_escrito) > TEXTO_HISTERESIS_DEG ||
        fabsf(roll  - s_roll_escrito)  > TEXTO_HISTERESIS_DEG) {
        s_pitch_escrito = pitch;
        s_roll_escrito  = roll;
        s_texto_escrito = true;
        char buf[16];
        /* El grado va pegado a la cifra y en la misma etiqueta: separarlo en su
         * propia etiqueta (como la "V" y la "A" de la bateria) obligaria a
         * fijar tres huecos para un texto que cambia de ancho con el signo. */
        snprintf(buf, sizeof(buf), "%+.1f\xC2\xB0", pitch);
        lv_label_set_text(s_val_pitch, buf);
        snprintf(buf, sizeof(buf), "%+.1f\xC2\xB0", roll);
        lv_label_set_text(s_val_roll, buf);
    }
    /* El mensaje FINAL del boton de calibrar ("Calibrado", "No he podido
     * guardarlo") se queda 2 s a la vista: antes se borraba en el tick
     * siguiente (200 ms) y el usuario casi no lo veia. Aqui solo se borra
     * cuando su cuenta atras ha vencido; "Calibrando..." no lleva marca (ver
     * calib_btn_cb), asi que nunca se borra por tiempo mientras calibra. */
    if (s_status_ms && lv_tick_elaps(s_status_ms) >= STATUS_VISIBLE_MS) {
        s_status_ms = 0;
        lv_label_set_text(s_label_status, "");
    }
}

/* Pausa/reanuda la lectura periodica del ADXL345 segun si esta pantalla es
 * la que se ve ahora mismo. Ver el comentario de la creacion del timer. */
static void screen_evento_cb(lv_event_t *e)
{
    if (!s_timer) return;
    if (lv_event_get_code(e) == LV_EVENT_SCREEN_LOADED) {
        lv_timer_resume(s_timer);
    } else {
        lv_timer_pause(s_timer);
    }
}

/* Una LECTURA: "CABECEO" encima y la cifra debajo, las dos centradas en una
 * columna de ancho fijo. Antes era una fila con el rotulo a la izquierda y la
 * cifra a la derecha en letra 26/40; el dueno lo pidio mas pequeno (el grafico
 * manda) y en dos columnas, porque dos filas de 78 px se comen 18 px que ahora
 * tiene el nivel.
 *
 * Los anchos estan MEDIDOS con las fuentes del proyecto: "BALANCEO" mide 98 px
 * en la letra de pie (18) y el valor mas ancho que puede salir, "-180.0", 106
 * en la cifra (30); con 120 de columna entran los dos con aire (14 px). El
 * ancho fijo es lo que impide que la cifra baile: el centro de la columna no
 * cambia aunque el numero pase de "+9.9" a "-14.2". */
#define LECT_ALTO     60
#define LECT_COL_W    120
#define LECT_HUECO    16
#define LECT_Y        320   /* alto del dial (312) + 8 de aire */

static lv_obj_t *make_readout(lv_obj_t *padre, const char *etiqueta,
                              lv_coord_t dx, lv_obj_t **valor_out)
{
    lv_obj_t *col = lv_obj_create(padre);
    lv_obj_remove_style_all(col);
    lv_obj_set_size(col, LECT_COL_W, LECT_ALTO);
    lv_obj_clear_flag(col, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(col, LV_ALIGN_TOP_MID, dx, LECT_Y);

    lv_obj_t *l = lv_label_create(col);
    lv_label_set_text(l, etiqueta);
    lv_obj_set_style_text_color(l, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_text_font(l, &FUENTE_PIE, 0);
    lv_obj_set_width(l, LECT_COL_W);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 0);

    lv_obj_t *v = lv_label_create(col);
    lv_label_set_text(v, "--");
    /* Blanco de dato, por el token de rol: las dos cifras son el dato que se
     * mira y no llevan color de estado (el estado lo dice la burbuja). */
    lv_obj_set_style_text_color(v, UI_COLOR_TEXT, 0);
    lv_obj_set_style_text_font(v, &FUENTE_MEDIA, 0);
    lv_obj_set_width(v, LECT_COL_W);
    lv_obj_set_style_text_align(v, LV_TEXT_ALIGN_CENTER, 0);
    /* Justo debajo del rotulo, con SU alto de linea medido (22), no a ojo. */
    lv_obj_align(v, LV_ALIGN_TOP_MID, 0, lv_font_get_line_height(&FUENTE_PIE));
    if (valor_out) *valor_out = v;
    return col;
}

/* DIAGNOSTICO: vuelca el arbol de esta pantalla. */
void view_inclinacion_diag_arbol(void)
{
    lv_obj_t *scr = lv_screen_active();
    if (!scr) return;
    ESP_LOGW("diag", "MARCA-INCL: %dx%d", (int)lv_obj_get_width(scr), (int)lv_obj_get_height(scr));
    for (int i = 0; i < lv_obj_get_child_count(scr); i++) {
        lv_obj_t *c = lv_obj_get_child(scr, i);
        ESP_LOGW("diag", "MARCA-INCL [%d] %dx%d en (%d,%d)", i,
                 (int)lv_obj_get_width(c), (int)lv_obj_get_height(c),
                 (int)lv_obj_get_x(c), (int)lv_obj_get_y(c));
        for (int j = 0; j < lv_obj_get_child_count(c); j++) {
            lv_obj_t *g = lv_obj_get_child(c, j);
            ESP_LOGW("diag", "MARCA-INCL   [%d.%d] %dx%d en (%d,%d)", i, j,
                     (int)lv_obj_get_width(g), (int)lv_obj_get_height(g),
                     (int)lv_obj_get_x(g), (int)lv_obj_get_y(g));
        }
    }
}

/* Brujula: circulo con N/E/S/O y una aguja que gira al rumbo. Debajo, el
 * rumbo en grados y la calidad del magnetometro (0-3): sin calibrar, el
 * rumbo no vale y se avisa en ambar. */
static void make_brujula(lv_obj_t *zona)
{
    /* El contenedor mide el BLOQUE (aro 264 + 8 + rumbo 48 = 320) mas el hueco
     * hasta el aviso (16) y el aviso (22): 358, redondeado a 360 (rejilla de
     * 4, sobran 2 por abajo). Va a BRUJULA_Y (16): asi el bloque queda con 16
     * de aire arriba y 16 hasta el aviso, centrado en el hueco que le dejan el
     * aviso y la linea de estado del boton. Es el bloque que se esconde entero
     * cuando el sensor no tiene brujula (ADXL345): el boton de calibrar NO va
     * aqui dentro, porque el nivel si existe en esa placa. */
    s_brujula = lv_obj_create(zona);
    lv_obj_set_size(s_brujula, ZONA_ANCHO, 360);
    lv_obj_set_style_bg_opa(s_brujula, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_brujula, 0, 0);
    lv_obj_set_style_pad_all(s_brujula, 0, 0);
    lv_obj_clear_flag(s_brujula, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(s_brujula, LV_ALIGN_TOP_MID, 0, BRUJULA_Y);

    lv_obj_t *cj = lv_obj_create(s_brujula);
    lv_obj_set_size(cj, BRUJULA_DIAM, BRUJULA_DIAM);
    lv_obj_set_style_radius(cj, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(cj, UI_COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(cj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(cj, 4, 0);
    lv_obj_set_style_border_color(cj, UI_COLOR_CARD_BORDER, 0);
    lv_obj_set_style_pad_all(cj, 0, 0);
    lv_obj_clear_flag(cj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(cj, LV_ALIGN_TOP_MID, 0, 0);

    /* Puntos cardinales: N en rojo arriba, el resto en gris. A 104 del centro
     * de un aro de 264, la letra (33 de alto) queda a 7 px del borde interior:
     * se lee entera y no se pega a la circunferencia. */
    static const struct { const char *t; int x, y; } pts[4] = {
        {"N",  0, -BRUJULA_CARDINAL_OFF}, {"S",  0,  BRUJULA_CARDINAL_OFF},
        {"E",  BRUJULA_CARDINAL_OFF, 0},  {"O", -BRUJULA_CARDINAL_OFF, 0},
    };
    for (int i = 0; i < 4; i++) {
        lv_obj_t *l = lv_label_create(cj);
        lv_label_set_text(l, pts[i].t);
        lv_obj_set_style_text_font(l, &FUENTE_NORMAL, 0);
        lv_obj_set_style_text_color(l, (i == 0) ? UI_COLOR_RED : UI_COLOR_TEXT_DIM, 0);
        lv_obj_align(l, LV_ALIGN_CENTER, pts[i].x, pts[i].y);
    }

    /* AGUJA DIBUJADA CON TRIANGULOS (09-nov-2026). La referencia del dueño es
     * una aguja de triangulos rellenos y afilados, con un buje blanco en el
     * centro; con rectangulos no se consigue. LVGL 9 trae lv_draw_triangle, asi
     * que la aguja se PINTA en el evento de dibujo del aro (por debajo de las
     * letras N/E/S/O y del buje) y el angulo se recalcula al cambiar el rumbo:
     * no hay objetos girando, no hay bordes dentados y el triangulo se ve
     * afilado en cualquier direccion. */
    s_rosa = cj;
    lv_obj_add_event_cb(cj, brujula_draw_cb, LV_EVENT_DRAW_MAIN_END, NULL);

    /* buje: circulo blanco con aro gris en el centro. 40 px (era 36 en el aro
     * de 224 y 24 en el de 150): escala con el aro para que la aguja no salga
     * de la nada. */
    lv_obj_t *buje = lv_obj_create(cj);
    lv_obj_set_size(buje, 40, 40);
    lv_obj_set_style_radius(buje, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(buje, UI_COLOR_TEXT, 0);
    lv_obj_set_style_bg_opa(buje, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(buje, 4, 0);
    lv_obj_set_style_border_color(buje, UI_COLOR_TEXT_DIM, 0);
    lv_obj_clear_flag(buje, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_center(buje);

    /* El rumbo, debajo y en grande: es el dato que se mira. A 272 (264 del aro
     * + 8 de aire) para que la aguja no se pegue al texto. */
    s_rumbo = lv_label_create(s_brujula);
    lv_label_set_text(s_rumbo, "--");
    lv_obj_set_style_text_font(s_rumbo, &FUENTE_GRANDE, 0);
    lv_obj_set_style_text_color(s_rumbo, UI_COLOR_TEXT, 0);
    lv_obj_align(s_rumbo, LV_ALIGN_TOP_MID, 0, 272);

    /* El aviso de calibracion va JUSTO DEBAJO DEL BLOQUE (16 px, que es el aire
     * que le toca ahora que el bloque se centra) y no pegado al rumbo: con el
     * bloque centrado, el hueco de abajo es el mismo que el de arriba. Sigue
     * siendo una nota del instrumento (letra de pie, 18, para que no compita
     * con el dato) y va dentro de este contenedor para que desaparezca con la
     * brujula si el sensor no la tiene. El texto lo pone refresh_cb: ambar sin
     * calibrar y "brujula calibrada" en gris a 3/3. */
    s_rumbo_cal = lv_label_create(s_brujula);
    lv_label_set_text(s_rumbo_cal, "");
    lv_obj_set_style_text_font(s_rumbo_cal, &FUENTE_PIE, 0);
    lv_obj_set_style_text_color(s_rumbo_cal, UI_COLOR_TEXT_DIM, 0);
    lv_obj_align(s_rumbo_cal, LV_ALIGN_TOP_MID, 0, BRUJULA_AVISO_Y);
}

void view_inclinacion_create(lv_obj_t *parent)
{
    lv_obj_set_style_bg_color(parent, UI_COLOR_BG, 0);
    lv_obj_set_style_bg_opa(parent, LV_OPA_COVER, 0);
    lv_obj_clear_flag(parent, LV_OBJ_FLAG_SCROLLABLE);
    /* Sin flex: la banda de rotulos, la raya y las dos zonas van a coordenadas
     * fijas (ver la cabecera del fichero). Asi una fila que se esconde no
     * arrastra a las demas, que es lo que pasaba con la columna flex de
     * antes. */
    lv_obj_set_style_pad_all(parent, 0, 0);

    /* ── BANDA DE ROTULOS: uno por zona, el MISMO estilo en los dos ─────
     * Antes habia un unico "INCLINACION" centrado. El dueno pidio "separar
     * inclinacion y brujula cada una en su lado", y un rotulo pequeno sobre
     * cada zona lo dice antes que ninguna otra cosa. En 18 px (FUENTE_PIE): son
     * etiquetas, no datos, y no tienen que competir con los instrumentos. Las
     * letras separadas, como en la P4, pero con el token, no a mano. */
    lv_obj_t *rot_izq = lv_label_create(parent);
    lv_label_set_text(rot_izq, "INCLINACION");
    lv_obj_set_style_text_color(rot_izq, UI_COLOR_VIOLET, 0);
    lv_obj_set_style_text_font(rot_izq, &FUENTE_PIE, 0);
    lv_obj_set_style_text_letter_space(rot_izq, UI_LS_TITULO, 0);
    lv_obj_align(rot_izq, LV_ALIGN_TOP_MID,
                 -(ZONA_ANCHO + ZONA_HUECO) / 2, ROTULO_Y);

    lv_obj_t *rot_der = lv_label_create(parent);
    lv_label_set_text(rot_der, "ORIENTACION");
    lv_obj_set_style_text_color(rot_der, UI_COLOR_VIOLET, 0);
    lv_obj_set_style_text_font(rot_der, &FUENTE_PIE, 0);
    lv_obj_set_style_text_letter_space(rot_der, UI_LS_TITULO, 0);
    lv_obj_align(rot_der, LV_ALIGN_TOP_MID,
                 (ZONA_ANCHO + ZONA_HUECO) / 2, ROTULO_Y);

    /* La RAYA que separa las dos zonas: 2 px de CARD_BORDER (el gris de los
     * bordes de tarjeta, que sobre el fondo se ve sin gritar) en el CENTRO
     * EXACTO de la pantalla (x=400: el hueco entre zonas son 16 px, asi que
     * queda a 8 de cada una). Del alto del contenido (8..468) para que la
     * pantalla quede partida en dos ya desde la altura de los rotulos. */
    lv_obj_t *raya = lv_obj_create(parent);
    lv_obj_set_size(raya, 2, 460);
    lv_obj_set_style_bg_color(raya, UI_COLOR_CARD_BORDER, 0);
    lv_obj_set_style_bg_opa(raya, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(raya, 0, 0);
    lv_obj_clear_flag(raya, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(raya, LV_ALIGN_TOP_MID, 0, ROTULO_Y);

    /* ── ZONA IZQUIERDA: la inclinacion ────────────────────────────────
     * El nivel manda (312 px; es lo que pide el dueno y lo que da el alto con
     * las lecturas y el pie en una sola fila), debajo las dos lecturas en
     * columna y, pegados al pie, el boton de calibrar Y "NIVELADA" (que calibra
     * el nivel, asi que vive con el nivel). Todo centrado en la misma columna
     * de 380 para que se lea como un bloque. */
    lv_obj_t *left = lv_obj_create(parent);
    lv_obj_set_size(left, ZONA_ANCHO, ZONA_ALTO);
    lv_obj_set_pos(left, MARGEN_PAGINA, ZONA_Y);
    lv_obj_set_style_bg_opa(left, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(left, 0, 0);
    lv_obj_set_style_pad_all(left, 0, 0);
    lv_obj_clear_flag(left, LV_OBJ_FLAG_SCROLLABLE);

    s_circle = lv_obj_create(left);
    lv_obj_set_size(s_circle, LEVEL_RADIUS * 2, LEVEL_RADIUS * 2);
    lv_obj_set_style_radius(s_circle, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_circle, UI_COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(s_circle, LV_OPA_COVER, 0);
    /* 4 px, el mismo borde que el aro de la brujula: son los dos
     * instrumentos de la pantalla y se dibujan igual. */
    lv_obj_set_style_border_width(s_circle, 4, 0);
    /* Rojo FIJO: es el ultimo escalon del semaforo (mas de MAX_DEG_SHOWN, o
     * sea mas de 6 grados, el tope del dial). Antes
     * cambiaba de color con la inclinacion, pero ahora eso lo dice la bola, y
     * dos cosas cambiando a la vez confunden mas que informan. */
    lv_obj_set_style_border_color(s_circle, lv_color_hex(COL_MAL), 0);
    lv_obj_clear_flag(s_circle, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(s_circle, LV_ALIGN_TOP_MID, 0, 0);

    /* Anillos de referencia, de fuera adentro. El del centro es la zona de
     * NIVELADO y va en verde: cuando la bola entra ahi, ya puedes parar. Es
     * pequeno (NIVELADO_DEG es 1 grado, que a esta escala son 26 px de radio,
     * 52 de aro) y la propia bola lo tapa -- a proposito: taparlo ES la senal. */
    make_ovalo(s_circle);
    make_anillo(s_circle, RADIO_DE(NIVELADO_DEG), COL_NIVEL, 2);

    /* Cruz central de referencia (nivel = 0,0), de lado a lado */
    /* 2 px y gris claro: a 1 px y en gris oscuro sobre el fondo casi negro del
     * dial no se veia, que es como no tenerla. */
    lv_obj_t *cross_h = lv_obj_create(s_circle);
    lv_obj_set_size(cross_h, LEVEL_RADIUS * 2, 2);
    lv_obj_set_style_bg_color(cross_h, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_bg_opa(cross_h, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(cross_h, 0, 0);
    lv_obj_clear_flag(cross_h, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_center(cross_h);

    lv_obj_t *cross_v = lv_obj_create(s_circle);
    lv_obj_set_size(cross_v, 2, LEVEL_RADIUS * 2);
    lv_obj_set_style_bg_color(cross_v, UI_COLOR_TEXT_DIM, 0);
    lv_obj_set_style_bg_opa(cross_v, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(cross_v, 0, 0);
    lv_obj_clear_flag(cross_v, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_center(cross_v);

    /* Cuanto vale cada anillo, escrito. Sin esto los anillos decoran pero no
     * miden. */
    make_rotulo_anillo(s_circle, RADIO_DE(NIVELADO_DEG), "1", COL_NIVEL);
    make_rotulo_anillo(s_circle, RADIO_DE(AMBAR_ROLL_DEG), "3", COL_CASI);
    /* El "6" de fuera va 8 px hacia dentro: a radio completo el rotulo cae
     * justo sobre el borde del dial y lo pisa (medido en el volcado). */
    make_rotulo_anillo(s_circle, LEVEL_RADIUS - 8, "6\xC2\xB0", COL_MAL);

    s_bubble = lv_obj_create(s_circle);
    lv_obj_set_size(s_bubble, BUBBLE_RADIUS * 2, BUBBLE_RADIUS * 2);
    lv_obj_set_style_radius(s_bubble, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_bubble, UI_COLOR_GREEN, 0);
    lv_obj_set_style_bg_opa(s_bubble, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_bubble, 0, 0);
    lv_obj_clear_flag(s_bubble, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_center(s_bubble);

    /* Las dos lecturas: 312 del dial + 8 + 60 de la banda + 4 + 48 del pie (el
     * boton y "NIVELADA" en la misma fila) = 432, el alto de la zona justo. Si
     * se toca una, hay que tocar el reparto entero (las constantes de arriba). */
    s_row_pitch = make_readout(left, "CABECEO", -(LECT_COL_W + LECT_HUECO) / 2,
                               &s_val_pitch);
    s_row_roll  = make_readout(left, "BALANCEO",  (LECT_COL_W + LECT_HUECO) / 2,
                               &s_val_roll);

    /* El aviso de que no hay sensor ocupa el hueco de las dos columnas: 316 lo
     * deja en la banda que va del dial (312) al pie (384) -- son dos lineas de
     * 33 = 66, que no caben en los 60 de la banda de lecturas, de ahi que
     * empiece 4 px antes. */
    s_sin_sensor = lv_label_create(left);
    lv_label_set_text(s_sin_sensor, "Sensor de nivel\nno detectado");
    lv_obj_set_style_text_color(s_sin_sensor, UI_COLOR_YELLOW, 0);
    lv_obj_set_style_text_font(s_sin_sensor, &FUENTE_NORMAL, 0);
    lv_obj_set_style_text_align(s_sin_sensor, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(s_sin_sensor, LECT_COL_W * 2 + LECT_HUECO);
    lv_obj_align(s_sin_sensor, LV_ALIGN_TOP_MID, 0, 316);
    lv_obj_add_flag(s_sin_sensor, LV_OBJ_FLAG_HIDDEN);

    /* "NIVELADA" en verde: es la respuesta que se busca al colocar las rampas,
     * y se lee desde fuera de la autocaravana. Ahora comparte la fila del pie
     * con el boton (a su izquierda) en vez de tener linea propia: es la linea
     * que paga los 48 px que gana el dial. Sigue siendo el texto mas grande
     * despues de los instrumentos (letra 30) y crece hacia la derecha, asi que
     * la alineada a la izquierda queda a 29 px del boton (151 + 29 + 200 = 380). */
    s_label_nivel = lv_label_create(left);
    lv_label_set_text(s_label_nivel, "");
    lv_obj_set_style_text_color(s_label_nivel, UI_COLOR_GREEN, 0);
    lv_obj_set_style_text_font(s_label_nivel, &FUENTE_MEDIA, 0);
    lv_obj_align(s_label_nivel, LV_ALIGN_TOP_LEFT, 0, NIVELADA_Y);

    /* El boton de calibrar, pegado al pie de la zona IZQUIERDA: calibra el
     * nivel, no la brujula, y estaba en la zona equivocada. 200x48 (era
     * 300x48): 48 es el alto del boton grande de la guia (UI_HEADER_H) y el
     * ancho es lo que queda al compartir la fila con "NIVELADA"; "Calibrar
     * nivel" mide 161 en letra 26, asi que sobran ~20 px de relleno a cada lado
     * y el blanco tactil sigue de sobra. Se alinea a la DERECHA de la zona para
     * quedar a 8 px de la raya, al lado de donde sale su respuesta. */
    s_calib_btn = lv_btn_create(left);
    lv_obj_set_size(s_calib_btn, BOTON_ANCHO, BOTON_ALTO);
    lv_obj_set_style_bg_color(s_calib_btn, UI_COLOR_BOTON, 0);
    lv_obj_add_event_cb(s_calib_btn, calib_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_align(s_calib_btn, LV_ALIGN_TOP_RIGHT, 0, PIE_Y);
    lv_obj_t *calib_lbl = lv_label_create(s_calib_btn);
    lv_label_set_text(calib_lbl, "Calibrar nivel");
    lv_obj_set_style_text_font(calib_lbl, &FUENTE_NORMAL, 0);
    lv_obj_center(calib_lbl);

    /* ── ZONA DERECHA: la orientacion ──────────────────────────────────
     * La brujula (264 px) NO se agranda: el dueno pedia centrarla en vertical,
     * que es lo que hace make_brujula con el bloque (16 de aire arriba, 16
     * hasta el aviso y el estado al pie). */
    lv_obj_t *right = lv_obj_create(parent);
    lv_obj_set_size(right, ZONA_ANCHO, ZONA_ALTO);
    lv_obj_set_pos(right, MARGEN_PAGINA + ZONA_ANCHO + ZONA_HUECO, ZONA_Y);
    lv_obj_set_style_bg_opa(right, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(right, 0, 0);
    lv_obj_set_style_pad_all(right, 0, 0);
    lv_obj_clear_flag(right, LV_OBJ_FLAG_SCROLLABLE);

    make_brujula(right);

    /* La respuesta de los dos botones de calibrar ("Calibrando...", "Calibrado",
     * "Girala en las tres direcciones", "Brujula calibrada", "No he podido
     * guardarlo") y los errores de lectura ("Error de lectura I2C").
     *
     * DESDE EL 23-nov-2026 COMPARTE LA FILA CON EL BOTON DE LA BRUJULA: el
     * boton ocupa los 200 px de la derecha, asi que la respuesta se queda con
     * 156 y con la letra de PIE (18): dos lineas de 22 caben en los 48 del
     * boton. Antes iba en 26 y con 360 de ancho, y entonces el boton no cabia. */
    s_label_status = lv_label_create(right);
    lv_label_set_text(s_label_status, "");
    lv_obj_set_style_text_color(s_label_status, UI_COLOR_TEXT_SOFT, 0);
    lv_obj_set_style_text_font(s_label_status, &FUENTE_PIE, 0);
    lv_obj_set_style_text_align(s_label_status, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_width(s_label_status, 156);
    lv_label_set_long_mode(s_label_status, LV_LABEL_LONG_WRAP);
    lv_obj_align(s_label_status, LV_ALIGN_TOP_LEFT, MARGEN_PAGINA, PIE_Y + 2);

    /* "Calibrar brujula", en el mismo pie que el del nivel, pegado a la
     * derecha de SU zona (los dos botones quedan a la misma altura y a la misma
     * distancia de su raya). Nace escondido: solo sirve si el sensor tiene
     * brujula, y refresh_cb lo enseña con ella. */
    s_cal_brujula_btn = lv_btn_create(right);
    lv_obj_set_size(s_cal_brujula_btn, BOTON_ANCHO, BOTON_ALTO);
    lv_obj_set_style_bg_color(s_cal_brujula_btn, UI_COLOR_BOTON, 0);
    lv_obj_add_event_cb(s_cal_brujula_btn, calib_brujula_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_align(s_cal_brujula_btn, LV_ALIGN_TOP_RIGHT, 0, PIE_Y);
    lv_obj_t *cal_b_lbl = lv_label_create(s_cal_brujula_btn);
    lv_label_set_text(cal_b_lbl, "Calibrar brújula");
    lv_obj_set_style_text_font(cal_b_lbl, &FUENTE_NORMAL, 0);
    lv_obj_center(cal_b_lbl);

    lv_obj_add_flag(s_brujula, LV_OBJ_FLAG_HIDDEN);   /* hasta saber si hay */
    lv_obj_add_flag(s_cal_brujula_btn, LV_OBJ_FLAG_HIDDEN);

    s_timer = lv_timer_create(refresh_cb, 200, NULL);
    /* Arranca en pausa: esta pantalla nace oculta (NAV_INFO es la que se ve
     * al arrancar, ver nav.c) y sin esto el ADXL345 se leeria por I2C real
     * (hasta 100 ms de timeout, ver tilt.c) 5 veces por segundo aunque nadie
     * este mirando esta vista. Se reanuda/pausa con los eventos de carga de
     * pantalla de LVGL, que "parent" (la screen entera) ya recibe al navegar
     * con el carrusel. Detectado auditando el 07-sep-2026. */
    lv_timer_pause(s_timer);
    lv_obj_add_event_cb(parent, screen_evento_cb, LV_EVENT_SCREEN_LOADED, NULL);
    lv_obj_add_event_cb(parent, screen_evento_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
}
