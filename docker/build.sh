#!/usr/bin/env bash
# Runs inside the build container. Source is mounted at /src; output goes to /src/dist:
#   dist/version.dll               PBZ Hook engine (goes next to PBZ.exe)
#   dist/plugins/PBZTrainer.dll    trainer plugin (goes in PBZHook\plugins)
#   *.syms                         symbol lists for resolving crash offsets
set -euo pipefail

CC=x86_64-w64-mingw32-gcc-posix
CXX=x86_64-w64-mingw32-g++-posix
OBJ=/tmp/obj
OUT=/src/dist
rm -rf "$OBJ" && mkdir -p "$OBJ"/{imgui,backends,minhook,engine,trainer} "$OUT/plugins"

DEFS="-DWIDL_EXPLICIT_AGGREGATE_RETURNS -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0A00 -DUNICODE -D_UNICODE -DNDEBUG"
# Plugins draw into the engine's ImGui context: every module compiles ImGui with this config.
IMCFG='-DIMGUI_USER_CONFIG="pbz_imconfig.h"'
COMMON="-O2 -g0 -fno-strict-aliasing $DEFS"
WARN="-Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers"
STATIC="-static -static-libgcc -static-libstdc++ -Wl,--no-insert-timestamp"

# Builds are byte-for-byte reproducible, so build.ps1 -Install skips unchanged files (and the
# running game doesn't reload an unchanged plugin). objcopy stamps the current time into the PE
# header when it strips a DLL: zero that and the header checksum (unused for user-mode DLLs).
strip_dll() {
  x86_64-w64-mingw32-objcopy --strip-all "$1" "$2"
  local pe
  pe=$(od -An -tu4 -j60 -N4 "$2" | tr -d ' ')
  printf '\0\0\0\0' | dd of="$2" bs=1 seek=$((pe + 8)) conv=notrunc status=none    # TimeDateStamp
  printf '\0\0\0\0' | dd of="$2" bs=1 seek=$((pe + 88)) conv=notrunc status=none   # CheckSum
}

echo "== Dear ImGui"
for f in imgui imgui_draw imgui_tables imgui_widgets; do
  $CXX -std=c++20 $COMMON $IMCFG -I/deps/imgui -I/src/sdk -c /deps/imgui/$f.cpp -o "$OBJ/imgui/$f.o"
done
$CXX -std=c++20 $COMMON $IMCFG -I/deps/imgui -I/src/sdk \
  -c /deps/imgui/backends/imgui_impl_win32.cpp -o "$OBJ/backends/imgui_impl_win32.o"
$CXX -std=c++20 $COMMON $IMCFG -I/deps/imgui -I/src/sdk -include /src/engine/compat/mingw_d3d12_compat.h \
  -c /deps/imgui/backends/imgui_impl_dx12.cpp -o "$OBJ/backends/imgui_impl_dx12.o"

echo "== HDE64 (MinHook's instruction length decoder)"
# Only the decoder is used: MinHook itself can't hook PBZ.exe, whose code is surrounded by
# reserved memory (it needs a free block within 2 GB of the hooked code). See engine/hooks.cpp.
$CC $COMMON -c /deps/minhook/src/hde/hde64.c -o "$OBJ/minhook/hde64.o"

echo "== PBZ Hook engine (version.dll)"
ENGINE_INC="-I/src/engine -I/src/sdk -I/deps/imgui -I/deps/imgui/backends -I/deps/minhook/src"
for f in /src/engine/*.cpp; do
  $CXX -std=c++20 $WARN $COMMON $IMCFG $ENGINE_INC -c "$f" -o "$OBJ/engine/$(basename "${f%.cpp}").o"
done
$CXX -shared -o "$OBJ/version_full.dll" "$OBJ"/engine/*.o "$OBJ"/imgui/*.o "$OBJ"/backends/*.o "$OBJ"/minhook/*.o \
  /src/engine/version.def $STATIC -Wl,--enable-stdcall-fixup \
  -ld3d12 -ldxgi -ld3dcompiler_47 -ldwmapi -limm32 -lgdi32 -luser32 -lkernel32 -lpsapi
x86_64-w64-mingw32-nm -C --defined-only -n "$OBJ/version_full.dll" > "$OUT/version.syms"
strip_dll "$OBJ/version_full.dll" "$OUT/version.dll"

if compgen -G "/src/trainer/*.cpp" > /dev/null; then
  echo "== PBZ Trainer plugin (PBZTrainer.dll)"
  for f in /src/trainer/*.cpp; do
    $CXX -std=c++20 $WARN $COMMON $IMCFG -I/src/trainer -I/src/sdk -I/deps/imgui \
      -c "$f" -o "$OBJ/trainer/$(basename "${f%.cpp}").o"
  done
  $CXX -shared -o "$OBJ/PBZTrainer_full.dll" "$OBJ"/trainer/*.o "$OBJ"/imgui/*.o $STATIC -luser32 -lkernel32
  x86_64-w64-mingw32-nm -C --defined-only -n "$OBJ/PBZTrainer_full.dll" > "$OUT/plugins/PBZTrainer.syms"
  strip_dll "$OBJ/PBZTrainer_full.dll" "$OUT/plugins/PBZTrainer.dll"
fi
ls -l "$OUT"/*.dll "$OUT"/plugins/*.dll 2>/dev/null || true
echo "OK"
