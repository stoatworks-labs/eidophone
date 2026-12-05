#!/usr/bin/env bash
#
# Build demo/eidophone-core.{js,wasm}: the plugin's own C++, compiled to
# WebAssembly for the browser demo. (woofer's script, which is mirrorball's,
# pinhole's and fountain's, with eidophone's files.)
#
#     demo/tools/build-wasm.sh          (needs emscripten: em++ on PATH, or EMXX=...)
#
# The output is COMMITTED, because the Cloudflare deploy has no build step:
# what is in demo/ is what is served. So is demo/wasm/inputs.sha256, the hash
# of every input below and of both outputs; demo/tools/check_shaders.py (run
# by tools/verify.sh) fails when a source file has changed since this last ran,
# which is the only way a stale .wasm can be noticed without emscripten. Rerun
# it after anything under source/ or external/earshot/ changes -- a regenerated
# StoatworksAbout.h included: the About block's buttons are parameters too.
#
# What goes in, and none of it is edited for the browser:
#
#   source/   Diag, Controls, Eigen, Modes, Plate, Audio, PassBuffer, Shaders
#             and Eidophone.cpp: CMakeLists.txt's eidophone_core, the whole of
#             it. The plugin class with its constructor and its clock; the
#             plate's modes (Rayleigh-Ritz on a Legendre basis for the square,
#             Bessel roots for the circle, in double, Modes.cpp and Eigen.cpp)
#             and its oscillators, exact per frame (Plate.cpp); the audio law
#             (Audio.cpp); every pass it draws, every uniform it sets and the GL
#             state it saves and puts back. Everything but the two
#             registrations (SourcePlugin.cpp, EffectPlugin.cpp), whose job the
#             page does.
#   external/earshot   the snapshot at 02306da, unpatched, built as its CMake
#             builds it with EARSHOT_CAPTURE=OFF: src/NoCapture.cpp in place of
#             miniaudio (Miniaudio.cpp and MiniaudioImpl.cpp are NOT compiled,
#             and miniaudio.h is never included), so this module has no device
#             backend at all. listDevices() is empty and selectDevice() of a
#             name reports Failed. Audio reaches the plugin only through
#             earshot's feed(), as edtest's does, or as Resolume's FFT buffer.
#   external/ffgl   the FFGL SDK's CFFGLPluginManager / CFFGLPlugin (parameter
#             bookkeeping, read back by the page as a host reads it), FFGLLog,
#             and ffglex's FFGLShader, FFGLFBO (PassBuffer's base), the screen
#             quad, the scoped bindings and FFGLUtilities.
#   demo/wasm glue.cpp (the host's calls, as C functions, and edtest's sine and
#             --bins buffer) and gl_shim.cpp (the five GL entry points WebGL2
#             cannot take as they are).
#
# GL itself is emscripten's WebGL2 library, bound by the page to its own
# context. `-D__linux__` is for the SDK's FFGLPlatform.h, which knows Windows,
# Linux and macOS and stops the build on anything else: told it is Linux, the
# SDK includes <GL/glew.h>, which emscripten provides. It is given only to the
# files that include the SDK.
#
# Flags follow CMakeLists.txt's Release build: -O3 -DNDEBUG, C++17. No
# pthreads: earshot's device worker would be a thread, and it is only ever
# started by selectDevice() with a name, which nothing here calls (the
# plugin's TableFor() takes a std::mutex, which a build without threads makes
# a no-op). WebAssembly has no fused multiply-add, so where clang fuses one on
# arm64 the browser rounds twice, and its sin, cos, exp, pow and the Bessel
# root-finding's are musl's rather than Apple's libm: the modes' and the
# oscillators' doubles need not agree with the Mac's bit for bit. What reaches
# the GPU is them as float. Pictures against edtest: AGENTS.md, "Browser demo".
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$REPO"

EMXX="${EMXX:-em++}"
command -v "$EMXX" >/dev/null 2>&1 || { echo "em++ not found (install emscripten, or set EMXX=)" >&2; exit 1; }
[[ -f external/ffgl/CMakeLists.txt ]] || { echo "FFGL SDK missing -- git submodule update --init --recursive" >&2; exit 1; }
[[ -f external/earshot/CMakeLists.txt ]] || { echo "external/earshot missing" >&2; exit 1; }

version="$( sed -n 's/^[[:space:]]*VERSION \([0-9.]*\)$/\1/p' CMakeLists.txt | sed -n 1p )"
[[ -n "$version" ]] || { echo "no VERSION in CMakeLists.txt" >&2; exit 1; }

SDK=external/ffgl/source/lib
ES=external/earshot
PLUGIN_SOURCES="Diag Controls Eigen Modes Plate Audio PassBuffer Shaders Eidophone"
# The plugin sources that include the SDK, and so need its platform define.
SDK_USERS="PassBuffer Eidophone"
# earshot's CMakeLists.txt's own list, with EARSHOT_CAPTURE=OFF's NoCapture.cpp.
EARSHOT_SOURCES="Capture Engine Fft HostFft Onsets Partials Pitch Stereo Tap Tempo ThirdOctave NoCapture"
SDK_SOURCES="ffgl/FFGLPluginManager ffgl/FFGLPluginSDK ffgl/FFGLLog ffglex/FFGLShader ffglex/FFGLFBO
             ffglex/FFGLScopedFBOBinding ffglex/FFGLScopedRenderBufferBinding ffglex/FFGLScopedTextureBinding
             ffglex/FFGLScopedSamplerActivation ffglex/FFGLScopedShaderBinding ffglex/FFGLScopedVAOBinding
             ffglex/FFGLScopedBufferBinding ffglex/FFGLScreenQuad ffglex/FFGLUtilities"

# Every source/*.cpp is either compiled here or one of the two registrations. A
# new file under source/ must be added to PLUGIN_SOURCES (or this line), not
# left out.
for file in source/*.cpp; do
	name="$( basename "$file" .cpp )"
	# ArenaPresets writes Resolume's preset folder; the page has none, and
	# Eidophone.cpp skips the call under __EMSCRIPTEN__.
	[[ "$name" == SourcePlugin || "$name" == EffectPlugin || "$name" == ArenaPresets || " $PLUGIN_SOURCES " == *" $name "* ]] \
		|| { echo "source/$name.cpp is not in PLUGIN_SOURCES -- add it, or say why it is left out" >&2; exit 1; }
done
# And every earshot source but the two miniaudio files, so a new one in a new
# snapshot cannot be left out quietly.
for file in "$ES"/src/*.cpp; do
	name="$( basename "$file" .cpp )"
	[[ "$name" == Miniaudio || "$name" == MiniaudioImpl || " $EARSHOT_SOURCES " == *" $name "* ]] \
		|| { echo "$ES/src/$name.cpp is not in EARSHOT_SOURCES -- add it, or say why it is left out" >&2; exit 1; }
done

OBJ="$( mktemp -d )"
trap 'rm -rf "$OBJ"' EXIT

INCLUDES=( -Isource -I"$SDK" -I"$ES/include" )
BASE=( -std=c++17 -DNDEBUG -DEIDOPHONE_VERSION="\"$version\"" "${INCLUDES[@]}" )
SDK_PLATFORM=( -D__linux__=1 )

objects=()
compile() {
	local src="$1" opt="$2"; shift 2
	local obj="$OBJ/$( echo "$src" | tr '/' '_' ).o"
	"$EMXX" "${BASE[@]}" "$opt" "$@" -c "$src" -o "$obj"
	objects+=( "$obj" )
}

for name in $PLUGIN_SOURCES; do
	if [[ " $SDK_USERS " == *" $name "* ]]; then
		compile "source/$name.cpp" -O3 "${SDK_PLATFORM[@]}"
	else
		compile "source/$name.cpp" -O3
	fi
done
for name in $EARSHOT_SOURCES; do
	compile "$ES/src/$name.cpp" -O3 -I"$ES/src"
done
for name in $SDK_SOURCES; do
	compile "$SDK/$name.cpp" -O3 "${SDK_PLATFORM[@]}"
done
compile demo/wasm/glue.cpp -O3 "${SDK_PLATFORM[@]}"
compile demo/wasm/gl_shim.cpp -O3

LINK=(
	-O3
	-sMODULARIZE=1 -sEXPORT_ES6=1 -sEXPORT_NAME=createEidophone
	-sENVIRONMENT=web
	-sALLOW_MEMORY_GROWTH=1 -sSTACK_SIZE=1048576
	-sMIN_WEBGL_VERSION=2 -sMAX_WEBGL_VERSION=2
	-sDYNAMIC_EXECUTION=0
	-sFILESYSTEM=1
	-sEXPORTED_RUNTIME_METHODS=GL,FS,UTF8ToString,HEAPF32
	-sEXPORTED_FUNCTIONS=_malloc,_free
)
"$EMXX" "${objects[@]}" "${LINK[@]}" -o demo/eidophone-core.js

#---------------------------------------------------------------------------
# The manifest check_shaders.py reads. Inputs first, then outputs.
#---------------------------------------------------------------------------
{
	echo "# demo/tools/build-wasm.sh, $( "$EMXX" --version | sed -n 1p )"
	echo "# FFGL SDK $( git -C external/ffgl rev-parse HEAD )"
	for name in $PLUGIN_SOURCES; do shasum -a 256 "source/$name.cpp"; done
	for header in source/*.h; do shasum -a 256 "$header"; done
	for name in $EARSHOT_SOURCES; do shasum -a 256 "$ES/src/$name.cpp"; done
	for header in "$ES"/src/*.h "$ES"/include/earshot/*.h; do shasum -a 256 "$header"; done
	for name in $SDK_SOURCES; do shasum -a 256 "$SDK/$name.cpp"; done
	shasum -a 256 demo/wasm/glue.cpp demo/wasm/gl_shim.cpp demo/tools/build-wasm.sh
	shasum -a 256 demo/eidophone-core.js demo/eidophone-core.wasm
} > demo/wasm/inputs.sha256

# Served as static files and committed: no executable bit (pinhole's trap).
chmod 644 demo/eidophone-core.js demo/eidophone-core.wasm

ls -l demo/eidophone-core.js demo/eidophone-core.wasm | awk '{ print "wrote " $NF ", " $5 " bytes" }'
