#!/bin/sh
# Builds the headless Linux test harness (development only).
set -e
cd "$(dirname "$0")"
mkdir -p build
cc -std=c11 -O2 -g -Wall -Wextra -Wno-missing-field-initializers -Wno-unused-parameter \
   -D_POSIX_C_SOURCE=200809L \
   -Ithird_party/sokol -Ithird_party/sokol/util -Ithird_party/stb \
   tools/harness_linux.c src/rain_scene.c src/rain_sim.c src/sokol_impl.c \
   -o build/harness -lEGL -lOpenGL -lm -ldl -lpthread
echo "built build/harness"
