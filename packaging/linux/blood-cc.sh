#!/bin/sh
# Wrapper for Blood C compilation on Linux: strips -fno-gnu-inline-asm so Blood's
# first-party pkg/ui ELF .deplibs __asm__ directives compile when consumed as a dep.
n=$#
i=0
while [ $i -lt $n ]; do
  a=$1
  shift
  if [ "$a" != "-fno-gnu-inline-asm" ]; then
    set -- "$@" "$a"
  fi
  i=$((i + 1))
done
exec "${BLOOD_REAL_CLANG:-clang}" "$@"
