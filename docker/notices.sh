#!/usr/bin/env bash
# Runs inside the build container: prints THIRD-PARTY-NOTICES.txt for the release zip, built from
# the license files of exactly what build.sh compiles and links into the DLLs.
# Usage: notices.sh <version>
set -euo pipefail
VERSION="${1:?version}"
DEB=/usr/share/doc/mingw-w64-x86-64-dev/copyright

# The text of the first "License: <name>" paragraph in Debian's copyright file that has one,
# unindented (" ." lines are blank lines).
license_text() {
  awk -v name="$1" '
    $0 == "License: " name { grab = 1; n = 0; next }
    grab && /^$/ { if (n > 0) exit; grab = 0; next }
    grab { print; n++ }' "$DEB" | sed -e 's/^ \.$//' -e 's/^ //'
}

rule() { printf '\n%s\n\n' "------------------------------------------------------------------------------"; }

cat <<EOF
PBZ Hook / PBZ Trainer v${VERSION}: third-party notices

PBZ Hook and PBZ Trainer are licensed under the GNU General Public License v3.0 (LICENSE.txt).
The complete source code of this release: https://github.com/kaixenberg/pbz-hook (tag v${VERSION}).
The DLLs also contain code from the projects below, under their own licenses.
EOF

rule
echo "1. Dear ImGui $(cd /deps/imgui && git describe --tags 2>/dev/null || echo) - https://github.com/ocornut/imgui"
echo
cat /deps/imgui/LICENSE.txt

rule
echo "2. MinHook $(cd /deps/minhook && git describe --tags 2>/dev/null || echo) - https://github.com/TsudaKageyu/minhook"
echo "   (only the HDE64 instruction-length decoder is used)"
echo
cat /deps/minhook/LICENSE.txt

rule
echo "3. MinGW-w64 runtime (statically linked) - https://www.mingw-w64.org/"
echo
echo "Copyright (c) 2009-2016 the mingw-w64 project"
echo
license_text "ZPL-2.1"

rule
echo "4. winpthreads, part of MinGW-w64 (statically linked)"
echo
echo "Copyright (c) 2011-2016 mingw-w64 project"
echo
license_text "expat"
echo
echo "pthread.h and pthread_compat.h: Copyright (c) 2010 Lockless Inc."
echo
license_text "BSD-3-clause-Lockless"
echo
echo "Portions: Copyright (c) 1992, 1993 The Regents of the University of California."
echo
license_text "BSD-3-clause"

rule
echo "5. GCC runtime libraries: libgcc and libstdc++ (statically linked)"
echo
echo "Copyright (C) Free Software Foundation, Inc. Licensed under the GNU General Public License"
echo "version 3 with the GCC Runtime Library Exception, version 3.1:"
echo "https://www.gnu.org/licenses/gcc-exception-3.1.html"
