#!/usr/bin/env bash
# test_compass.sh - El offset de la brujula con el rumbo GPS, sin placa.
#
# Compila main/compass_calculo.c (la cuenta pura, sin ESP-IDF) y el arnes
# test/test_compass.c con gcc -Werror. Es el mismo patron que los demas tests
# de host de la cabina: el fichero de produccion de verdad, no una copia.
#
# Uso: bash test/test_compass.sh
set -euo pipefail

AQUI=$(cd "$(dirname "$0")" && pwd)
RAIZ=$(cd "$AQUI/.." && pwd)

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

gcc -std=gnu11 -Wall -Wextra -Werror -O1 -I "$RAIZ/main" \
    "$RAIZ/main/compass_calculo.c" "$AQUI/test_compass.c" \
    -lm -o "$TMP/t"
"$TMP/t"
