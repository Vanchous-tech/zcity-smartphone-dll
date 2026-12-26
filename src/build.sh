#!/bin/bash
# Сборка обеих DLL на Linux: нужен zig (pip install ziglang). ZIG=путь ./build.sh
cd "$(dirname "$0")"; ZIG=${ZIG:-"python3 -m ziglang"}; mkdir -p ../bin; T=$(mktemp -d)
for a in x86_64:win64 x86:win32; do
  O=""
  for c in hook buffer trampoline hde/hde64 hde/hde32; do
    $ZIG cc -target ${a%:*}-windows-gnu -O2 -Iminhook/include -c minhook/src/$c.c -o $T/${a#*:}_${c##*/}.o || exit 1; O="$O $T/${a#*:}_${c##*/}.o"
  done
  $ZIG c++ -target ${a%:*}-windows-gnu -shared -O2 -s -std=c++17 -fno-exceptions -fno-rtti -Wall -Wno-unused-parameter -Wno-ignored-attributes -Wno-cast-function-type -Igmod -I. \
    module.cpp record.cpp capture.cpp audio.cpp $O ztphone.rc \
    -o ../bin/gmcl_ztphone_${a#*:}.dll -lole32 -lshell32 -luser32 -lmfuuid -ldxguid || exit 1
done
rm -rf $T ../bin/*.lib ../bin/*.pdb; ls -la ../bin
