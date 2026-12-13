# Brújula en la página del ADXL (BNO055)

**Estado: montada y funcionando; el 13-dic-2026 se corrigió el SIGNO del rumbo**
(la aguja salía espejada, ver el último apartado). Este fichero empezó como el
plan acordado el 29-oct-2026 y se conserva porque cuenta el porqué de cada pieza.

## Qué se quiere

Que la pantalla de cabina (5" y 3,5") enseñe una **brújula** que indique el norte,
en la página donde hoy está el nivel (la del ADXL345).

## Por qué no vale lo que hay

- **El ADXL345 no puede.** Es un acelerómetro: mide la gravedad, o sea qué lado
  está abajo. El rumbo no está ahí; para saber dónde está el norte hace falta una
  referencia magnética.
- **El GPS tampoco, parado.** El rumbo sobre el suelo (COG, campo 8 del RMC) solo
  existe mientras el vehículo se mueve; por debajo de 1-2 km/h el módulo repite el
  último o da basura. Y una brújula se mira aparcado. Además hoy la P4 solo parsea
  la velocidad, y **no manda posición ni rumbo** a propósito (decisión del
  23-ago-2026): llevarlo a las pantallas obligaría a subir el protocolo y regrabar
  las tres placas.

## Hardware elegido

**GY-BNO055** (chip BNO055 de Bosch, 12 × 20 mm, 3-5 V, I2C `0x28`):

- Lleva acelerómetro, giroscopio **y magnetómetro**, y **hace la fusión dentro**
  (un Cortex-M0): le pides los ángulos de Euler y te da el rumbo ya calculado.
- **Se autocalibra** y dice cuánto de bien (estado 0..3 del magnetómetro).
- 12 × 20 mm entra en el soporte del ADXL (~15,5 × 20) sin rehacerlo.

Cable: el **mismo de 4 hilos** del ADXL — 3V3, GND, **SDA a IO17**, **SCL a IO18**
(JST de la pantalla; bus I2C_NUM_1, ver la cabecera de `main/tilt.c`). Ojo con el
pad `PS`: tiene que quedar en **I2C** (de fábrica viene así).

## Plan

1. **Driver `brujula.c`**: `CHIP_ID` (0x00 = 0xA0), reset, modo **NDOF** (0x0C) y
   lectura de los ángulos de Euler (0x1A..0x1F, 1/16 de grado).
2. **`tilt_get(pitch, roll)` sigue igual por fuera**: la página de inclinación, el
   montaje girado 270° y lo que se guarda en las paradas no se tocan. Cambia el
   driver por dentro, no el contrato.
3. **Calibración en NVS** — lo que no se puede olvidar: **el BNO055 pierde la
   calibración al quitarle la corriente**, y en la autocaravana se va en cada
   parada. Se leen sus 22 bytes de compensación (0x55..0x6A) y se reinyectan al
   arrancar; si no, cada vez que se gira la llave pide calibrar otra vez.
4. **UI**: en la página del nivel, una rosa, la aguja al norte y un botón
   **Calibrar** (girar 360° con el vehículo). Y un aviso **«sin calibrar»**
   mientras el estado del magnetómetro sea bajo: en un vehículo de acero va a
   pasar más de lo que gustaría, y una aguja que miente es peor que un aviso.
5. **Declinación**: el chip da el norte **magnético**; en España son 0-2°, se
   compensa con una constante y ya.

## Lo que hay que comprobar en placa (no vale en el host)

- **Sentido de los ejes**: en el ADXL el soporte va girado 270° (`a_ejes_vehiculo`
   en `tilt.c`); en el BNO055 los ejes son otros y hay que volver a verificar en
  qué sentido sale el cabeceo y el balanceo. Es lo primero que hay que mirar.
- Que la **calibración aguanta un corte de corriente** (quitar y volver a poner).
- Que el rumbo cuadra con lo que marca un móvil o una brújula de mano, con el
  vehículo aparcado y en varias orientaciones.

## Orden de trabajo acordado

- Probar el driver **en la 5"** primero, dejando la **3,5" con el ADXL** como
  referencia (así siempre hay una pantalla que funciona si algo va mal).
- Cuando esté validado, se porta a la 3,5" (el código es gemelo; solo cambia la
  parte de LVGL, que en la 3,5" es la 8).

## Lo que NO se hace en esta tanda

- Rumbo por GPS (necesita protocolo nuevo y no sirve aparcado). Si algún día se
  quiere, lo útil es usarlo para **autocalibrar**: circulando recto, comparar con
  el rumbo del GPS y aprender el desvío sin el ritual del giro.

## El sentido del rumbo: la aguja espejada (13-dic-2026)

**El síntoma.** El dueño comparó la pantalla con Google Maps en la furgo y no
cuadraba. No era un desvío fijo de unos grados: **acertaba al norte y al sur y
mentía al este y al oeste** (miraba al este y la aguja se iba al oeste). Eso es
un ESPEJO, no un offset, y por eso el aprendizaje con el GPS no lo arreglaba: la
diferencia entre el COG y el rumbo bruto cambia con el rumbo, así que el tope de
45 grados tiraba casi todas las muestras y, cuando aprendía algo, era cerca del
norte o del sur (donde el espejo no se nota).

**La causa.** El registro de Euler del BNO055 no da un rumbo de brújula: da el
ángulo de giro según la **regla de la mano derecha** sobre su eje Z. Bosch lo
confirma en su foro: rotaciones intrínsecas y *"you can simply use the
right-hand rule to decide the increase direction"*. En esta placa el chip va
boca arriba (en reposo devuelve +9,8 m/s² en Z, o sea su Z al cielo), así que su
rumbo **crece en sentido antihorario** visto desde arriba: girando a la
izquierda. Una brújula cuenta al revés (N=0, E=90: horario).

**El arreglo.** Una sola conversión, `compass_rumbo_desde_bruto()` en
`compass_calculo.c` (negación y envoltura, no `360-bruto`: así el 0 se queda en
0), aplicada al salir del driver, en `tilt_get_heading()`. Todo lo de arriba
(aprendizaje con el GPS, offset, aguja y letra) habla ya en sentido de brújula.
Hay tres piezas que tienen que seguir juntas y las vigila la auditoría
(apartado 14):

- la cuenta, en `compass_calculo.c`, con test de host (`test_sentido_brujula`);
- su uso en `tilt.c`;
- la **versión del convenio** en la NVS (`brujula/ver`): un offset aprendido con
  el convenio viejo se tira al arrancar, porque aplicado al rumbo nuevo
  desviaría la aguja el doble.

**Cómo comprobarlo en la furgo (2 minutos, aparcado).** Con el móvil en Google
Maps (o una brújula de mano) mirando al norte, al este, al sur y al oeste:

| mirando a | la pantalla tiene que decir |
|---|---|
| norte | 0° N |
| este | 90° E |
| sur | 180° S |
| oeste | 270° O |

Si los cuatro cuadran, el signo está bien. Si este y oeste salen cambiados, es
el espejo otra vez: mira el apartado 14 de `test/auditar.sh`. Si al este sale
90 pero el resto se va 10-15 grados, eso ya es el offset de montaje y lo aprende
solo circulando recto un rato (o el magnetómetro, que dentro de un vehículo de
acero tiene lo suyo: el aviso de «gira el sensor» y el perfil guardado en NVS
son la mejor garantía que hay).
