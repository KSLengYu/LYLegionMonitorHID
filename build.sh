#!/bin/bash
# Copyright (c) 2026 KSLengYu
# SPDX-License-Identifier: BSD-2-Clause
set -euo pipefail
R="$(cd "$(dirname "$0")" && pwd)"
if [ -z "${SDKROOT:-}" ]; then
  if [ -d /Library/Developer/CommandLineTools/SDKs/MacOSX15.5.sdk ]; then
    SDK=/Library/Developer/CommandLineTools/SDKs/MacOSX15.5.sdk
  elif [ -d /Library/Developer/CommandLineTools/SDKs/MacOSX15.4.sdk ]; then
    SDK=/Library/Developer/CommandLineTools/SDKs/MacOSX15.4.sdk
  else
    SDK="$(xcrun --sdk macosx --show-sdk-path)"
  fi
else
  SDK="$SDKROOT"
fi

K="$SDK/System/Library/Frameworks/Kernel.framework/Headers"
OUT="$R/build"
B="$OUT/LegionMonitorHID.kext/Contents"
rm -rf "$OUT"
mkdir -p "$B/MacOS" "$OUT/obj"

xcrun clang++ -arch x86_64 -mmacosx-version-min=11.0 -fapple-kext -mkernel -nostdinc -isysroot "$SDK" -I"$K" \
  -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT -std=c++17 -fno-rtti -fno-exceptions -fno-builtin \
  -fno-common -O2 -Wall -Werror -Wno-unused-parameter -Wno-deprecated-declarations -Wno-inconsistent-missing-override \
  -Wno-overloaded-virtual -g0 -c "$R/LegionMonitorHID.cpp" -o "$OUT/obj/LegionMonitorHID.o"

xcrun clang++ -arch x86_64 -mmacosx-version-min=11.0 -fapple-kext -nostdlib -Xlinker -kext -lkmodc++ -lkmod -lcc_kext \
  "$OUT/obj/LegionMonitorHID.o" -o "$B/MacOS/LegionMonitorHID"

cp "$R/Info.plist" "$B/Info.plist"
codesign -s - -f "$OUT/LegionMonitorHID.kext" >/dev/null 2>&1 || true

nm -g "$B/MacOS/LegionMonitorHID" | grep _kmod_info
VER=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$R/Info.plist" 2>/dev/null || echo 0.1.0)
echo "built LegionMonitorHID $VER ($(stat -f %z "$B/MacOS/LegionMonitorHID") B) -> $OUT/LegionMonitorHID.kext"
