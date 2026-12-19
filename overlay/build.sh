#!/usr/bin/env bash
# Builds chaosgate_overlay.dll with llvm-mingw and copies it next to the launcher's layer manifest.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
TC="${LLVM_MINGW:?set LLVM_MINGW to an llvm-mingw folder}"
CXX="$TC/bin/x86_64-w64-mingw32-clang++"
TP="$HERE/../third_party"
OUT="$HERE/build"
if [ -n "${CHAOSGATE_PUBLIC:-}" ] && [ -n "${CHAOSGATE_TEST:-}" ]; then echo "CHAOSGATE_PUBLIC and CHAOSGATE_TEST are both set; not built" >&2; exit 1; fi
[ -n "${CHAOSGATE_PUBLIC:-}" ] && OUT="$HERE/build-public"
[ -n "${CHAOSGATE_TEST:-}" ] && OUT="$HERE/build-test"
mkdir -p "$OUT/obj"

DEFS=(-DIMGUI_USER_CONFIG='"cg_imconfig.h"' -DIMGUI_IMPL_VULKAN_NO_PROTOTYPES -DVK_NO_PROTOTYPES -DVK_USE_PLATFORM_WIN32_KHR
      -DIMGUI_IMPL_WIN32_DISABLE_GAMEPAD -DNOMINMAX -DWIN32_LEAN_AND_MEAN -DUNICODE -D_UNICODE -DNDEBUG
      -DWIDL_EXPLICIT_AGGREGATE_RETURNS)
INCS=(-I"$HERE/src" -I"$TP/imgui" -I"$TP/imgui/backends" -I"$TP/Vulkan-Headers/include" -I"$TP/librashader/include")
FLAGS=(-ffile-prefix-map="$HERE/.."=/chaosgate -std=c++20 -O2 -g0 -Wall -Wno-unused-function -ffunction-sections -fdata-sections)

SRCS=("$HERE/src/layer.cpp" "$HERE/src/overlay.cpp" "$HERE/src/log.cpp" "$HERE/src/login.cpp" "$HERE/src/api.cpp" "$HERE/src/clipboard.cpp" "$HERE/src/host.cpp" "$HERE/src/memory.cpp" "$HERE/src/roottrap.cpp" "$HERE/src/codewrite.cpp" "$HERE/src/graphics.cpp" "$HERE/src/crt.cpp" "$HERE/src/post.cpp" "$HERE/src/post_preset.cpp" "$HERE/src/post_vk.cpp" "$HERE/src/post_dx12.cpp" "$HERE/src/textures.cpp" "$HERE/src/texswap.cpp" "$HERE/src/texswap_core.cpp" "$HERE/src/texswap_pack.cpp" "$HERE/src/texswap_dx12.cpp" "$HERE/src/textpage.cpp" "$HERE/src/safemem.cpp" "$HERE/src/rawmem.cpp"
      "$HERE/src/renderer.cpp" "$HERE/src/dx12.cpp" "$HERE/src/shaderpatch.cpp" "$HERE/src/ultrawide.cpp" "$HERE/src/hudlayout.cpp" "$HERE/src/smoothfields.cpp" "$HERE/src/textures_dx12.cpp" "$HERE/src/guard.cpp"
      "$TP/imgui/imgui.cpp" "$TP/imgui/imgui_draw.cpp" "$TP/imgui/imgui_tables.cpp" "$TP/imgui/imgui_widgets.cpp"
      "$TP/imgui/imgui_demo.cpp" "$TP/imgui/backends/imgui_impl_vulkan.cpp" "$TP/imgui/backends/imgui_impl_win32.cpp"
      "$TP/imgui/backends/imgui_impl_dx12.cpp")

[ -n "${CHAOSGATE_TEST:-}" ] && DEFS+=(-DCG_TEST)
if [ -d "$HERE/src/ext" ] && [ -z "${CHAOSGATE_PUBLIC:-}" ]; then
  DEFS+=(-DCG_EXT)
  SRCS+=("$HERE"/src/ext/*.cpp)
fi

# CHAOSGATE_JOBS caps how many compiles run at once; unset or 0 starts them all.
JOBS="${CHAOSGATE_JOBS:-0}"
OBJS=()
PIDS=()
for s in "${SRCS[@]}"; do
  o="$OUT/obj/$(basename "${s%.cpp}").o"
  extra=()
  case "$s" in
    # d3d12.dll, dxgi.dll and d3dcompiler_47.dll stay out of the import table; dx12.cpp resolves these at run time.
    *imgui_impl_dx12.cpp) extra=(-w -DCreateDXGIFactory1=cg_CreateDXGIFactory1 -DD3DCompile=cg_D3DCompile) ;;
    "$TP"/*) extra=(-w) ;;
    *memory.cpp|*roottrap.cpp|*codewrite.cpp|*graphics.cpp|*texswap*.cpp|*safemem.cpp|*guard.cpp|*/ext/*.cpp) extra=(-fms-extensions) ;;
  esac
  rm -f "$o"
  "$CXX" "${FLAGS[@]}" "${extra[@]}" "${DEFS[@]}" "${INCS[@]}" -c "$s" -o "$o" &
  PIDS+=($!)
  OBJS+=("$o")
  if [ "$JOBS" -gt 0 ] && [ "${#PIDS[@]}" -ge "$JOBS" ]; then
    for pid in "${PIDS[@]}"; do
      wait "$pid" || { echo "compile failed" >&2; exit 1; }
    done
    PIDS=()
  fi
done
for pid in "${PIDS[@]}"; do
  wait "$pid" || { echo "compile failed" >&2; exit 1; }
done

"$CXX" -shared -static -s -Wl,--gc-sections -o "$OUT/chaosgate_overlay.dll" "${OBJS[@]}" \
  "$HERE/src/exports.def" -luser32 -lgdi32 -ldwmapi -limm32 -lversion -lcrypt32

mkdir -p "$OUT/compat"
"$TC/bin/x86_64-w64-mingw32-clang" -shared -s -O2 -o "$OUT/compat/d3dx9_43.dll" "$HERE/compat/d3dx9_43.c"

if [ -n "${CHAOSGATE_TEST:-}" ]; then
  cp "$HERE/../launcher/ChaosGate.Launcher/overlay/VkLayer_chaosgate_overlay.json" "$OUT/"
  echo "built test layer $OUT/chaosgate_overlay.dll"
  exit 0
fi
if [ -n "${CHAOSGATE_PUBLIC:-}" ]; then
  echo "built $OUT/chaosgate_overlay.dll"
  exit 0
fi
DEST="$HERE/../launcher/ChaosGate.Launcher/overlay"
cp "$OUT/chaosgate_overlay.dll" "$DEST/"
echo "built $OUT/chaosgate_overlay.dll -> $DEST"
