#!/bin/sh
# Build the native addon (plain C, N-API only).
set -e
cd "$(dirname "$0")"
# No -march flag: the bulk of the code must run on any x86-64, and only the
# AVX2 search function carries its own target("avx2") attribute, gated at
# runtime by a CPUID check.
gcc -O3 -std=c11 -shared -fPIC -I/usr/include/node \
  -Wall -Wextra -Wno-unused-parameter \
  -o diff.node diff.c
ls -la diff.node
