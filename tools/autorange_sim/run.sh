#!/bin/sh
# Build autorange_sim and run every policy on the traces in $1 (table.txt,
# *.txt from prep.py). CXX as for tests_native (macOS 27: the sysroot wrapper).
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
FW="$HERE/../../firmware/newhorizons_os"
DIR="$1"
"${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra -Werror -I"$HERE/../../firmware/libraries/nhos_core/src" -I"$FW" \
  "$HERE/autorange_sim.cpp" "$FW/AutoRangePolicy.cpp" "$FW/RangeMath.cpp" -o "$DIR/autorange_sim"
for tr in "$DIR"/*.txt; do
  case "$(head -c 5 "$tr")" in "rows "*) ;; *) continue ;; esac
  name="$(basename "$tr" .txt)"
  [ "$name" = table ] && continue
  for p in legacy v2-prop v2 v2-hdr; do
    "$DIR/autorange_sim" "$DIR/table.txt" "$tr" "$p" "$DIR/${name}_$p.csv" | sed "s/^/trace=$name /"
  done
done
