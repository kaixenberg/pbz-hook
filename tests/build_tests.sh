#!/usr/bin/env bash
# Runs inside the build container: builds the standalone tests into /src/dist/tests.
set -euo pipefail
CXX=x86_64-w64-mingw32-g++-posix
OUT=/src/dist/tests
T=/tmp/testobj
mkdir -p "$OUT"
rm -rf "$T" && mkdir -p "$T"
DEFS="-DWIDL_EXPLICIT_AGGREGATE_RETURNS -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0A00 -DNDEBUG"
WARN="-Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers"
STATIC="-static -static-libgcc -static-libstdc++"

echo "== guarded_copy_test.exe"
$CXX -std=c++20 -O2 $WARN $DEFS -I/src/engine \
  /src/tests/guarded_copy_test.cpp /src/engine/safe_mem.cpp $STATIC -o "$OUT/guarded_copy_test.exe"

echo "== overlay_composite_test.exe (engine/overlay_composite.cpp on WARP)"
for f in imgui imgui_draw imgui_tables imgui_widgets; do
  $CXX -std=c++20 -O2 $DEFS -I/deps/imgui -c /deps/imgui/$f.cpp -o "$T/$f.o"
done
$CXX -std=c++20 -O2 $DEFS -I/deps/imgui -include /src/engine/compat/mingw_d3d12_compat.h \
  -c /deps/imgui/backends/imgui_impl_dx12.cpp -o "$T/imgui_impl_dx12.o"
INC="-I/src/engine -I/deps/imgui -I/deps/imgui/backends"
$CXX -std=c++20 -O2 $WARN $DEFS $INC -c /src/engine/overlay_composite.cpp -o "$T/overlay_composite.o"
$CXX -std=c++20 -O2 $WARN $DEFS $INC -c /src/tests/overlay_composite_test.cpp -o "$T/overlay_composite_test.o"
$CXX -o "$OUT/overlay_composite_test.exe" "$T"/*.o $STATIC -ld3d12 -ldxgi -ld3dcompiler_47
ls -l "$OUT"
