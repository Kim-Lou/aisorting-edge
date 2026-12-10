#!/usr/bin/env bash
set -euo pipefail
edge=$(cd "$(dirname "$0")/../.." && pwd)
state="${AI_SORTING_STATE_DIR:-${XDG_STATE_HOME:-$HOME/.local/state}/ai-sorting-vision}"
ini="$state/vision.ini"
sdk="$edge/third_party/mvs-sdk"
export LD_LIBRARY_PATH="$sdk/lib/aarch64:$sdk/lib/aarch64/ThirdParty${RKNN_LIB_DIR:+:$RKNN_LIB_DIR}${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
fail() { echo "$*" >&2; exit 1; }
[[ "$(uname -s)/$(uname -m)" == Linux/aarch64 ]] || fail "Run on the K8C ARM64 Linux host."
mkdir -p "$state"
case "${1:-}" in
  prepare)
    shift
    args=("${LEGACY_INI:-$edge/vision/config.ini}" "$ini")
    if [[ $# -gt 0 ]]; then args+=("$@"); fi
    python3 "$edge/deploy/k8c/vision_config.py" "${args[@]}"
    ;;
  build)
    qmake="${QMAKE:-qmake}"
    [[ "$("$qmake" -query QT_VERSION)" == 5.* ]] || fail "Qt 5 qmake required"
    pkg-config --exists opencv4 || fail "opencv4 development files required"
    native="${AI_SORTING_NATIVE_DIR:-$edge}"
    if [[ "$native" == "$edge" ]]; then vision_bin="$edge/vision"; else vision_bin="$native"; fi
    mkdir -p "$state/build" "$vision_bin" "$native"
    (cd "$state/build"
     args=("$edge/vision/vision.pro")
     if [[ -n "${RKNN_INCLUDE_DIR:-}" && "$RKNN_INCLUDE_DIR" != /usr/include ]]; then args+=("INCLUDEPATH+=$RKNN_INCLUDE_DIR"); fi
     if [[ -n "${RKNN_LIB_DIR:-}" ]]; then args+=("LIBS+=-L$RKNN_LIB_DIR"); fi
     "$qmake" "${args[@]}"
     make -j"${BUILD_JOBS:-2}"
     install -m755 sorting_vision "$vision_bin/sorting_vision.new"
     mv "$vision_bin/sorting_vision.new" "$vision_bin/sorting_vision")
    c++ -std=c++11 -DMVS_INIT -I"$sdk/include" "$edge/mvs_probe.cpp" -L"$sdk/lib/aarch64" -lMvCameraControl -o "$native/mvs_probe.new"
    mv "$native/mvs_probe.new" "$native/mvs_probe"
    ;;
  core-tests)
    mkdir -p "$state/core-tests"
    cd "$state/core-tests"
    "${QMAKE:-qmake}" "$edge/vision/tests/tests.pro"
    make -j"${BUILD_JOBS:-2}" compiler_moc_source_make_all
    make -j"${BUILD_JOBS:-2}"
    ./pipeline_tests
    ;;
  ui-deps)
    python3 -m venv "$state/venv"
    "$state/venv/bin/pip" install -r "$edge/requirements.txt"
    ;;
  check|smoke|run)
    [[ -s "$ini" ]] || fail "Run prepare first"
    for bin in "$edge/vision/sorting_vision" "$edge/mvs_probe"; do
      [[ -x "$bin" ]] || fail "Run build first: $bin"
      libs=$(ldd "$bin") || fail "Cannot inspect $bin"
      [[ "$libs" != *"not found"* ]] || fail "$libs"
    done
    cd "$state"
    case "$1" in
      check)
        ip=$(python3 -c 'import configparser,sys;c=configparser.ConfigParser(interpolation=None);c.read(sys.argv[1]);print(c["camera"]["ip"])' "$ini")
        ip route get "$ip"
        found=$(timeout 15 "$edge/mvs_probe")
        echo "$found"
        awk -v ip="$ip" '$NF==ip {ok=1} END {exit !ok}' <<<"$found" || fail "Configured camera $ip not found by MVS"
        ;;
      smoke)
        timeout "${VISION_TIMEOUT:-45}" "$edge/vision/sorting_vision" "$ini" --smoke
        ;;
      run)
        [[ -x "$state/venv/bin/python" ]] || fail "Run ui-deps first"
        export AI_SORTING_VISION_INI="$ini" AI_SORTING_VISION_ONLY=1
        exec "$state/venv/bin/python" "$edge/main.py"
        ;;
    esac
    ;;
  *) fail "Usage: vision.sh {prepare [--model PATH]|build|ui-deps|core-tests|check|smoke|run}";;
esac
