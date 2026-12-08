#!/usr/bin/env bash
# run.sh - Los tests de host de la cabina (los que no necesitan placa).
#
# Es el atajo local: el CI y scripts/verificar_todo.sh lanzan estos mismos
# scripts uno a uno (con su nombre en el informe), y esto los junta para no
# tener que escribirlos de memoria. No compila el firmware.
#
# Lo que necesita cada uno lo dice su cabecera: casi todos piden solo gcc y
# python3; los que miran la P4 buscan el repo al lado (~/joint/p4).
#
# Uso: bash test/run.sh
#       bash test/run.sh test_compass.sh   # solo uno
set -euo pipefail
cd "$(dirname "$0")/.."

if [ "$#" -gt 0 ]; then
    for t in "$@"; do
        echo "=== $t ==="
        bash "test/$t"
    done
    exit 0
fi

for t in \
    viaje_cola_control.sh \
    viaje_cola_libre.sh \
    viaje_horario.sh \
    viaje_contadores.sh \
    reloj_cambio_hora.sh \
    viaje_tiempo_card.sh \
    estilo.sh \
    brillo_min.sh \
    viaje_diario.sh \
    viaje_cola_integracion.sh \
    ota_version.sh \
    sim_viaje.sh \
    glifos.sh \
    entrada_hostil.sh \
    fuentes_compiladas.sh \
    test_compass.sh
do
    echo "=== $t ==="
    bash "test/$t"
done
