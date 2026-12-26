#!/usr/bin/env bash
#
# Build OmniSubOperator: core library + standalone tests, and (when a velox
# source tree is provided) the velox plugin; then install.
#
# Usage:
#   ./build.sh [options] [--] [extra cmake args...]
#
# Options:
#   --velox-root=<dir>               velox repo root; enables the velox plugin
#                                    build (OMNI_SUBOP_BUILD_VELOX_PLUGIN=ON)
#   --velox-build-root=<dir>         velox build dir (generated headers)
#   --velox-dependency-prefix=<dir>  third-party deps prefix (folly/fmt/glog...)
#   --inline-core=<ON|OFF>           inline the core into the plugin (default ON)
#   --build-tests=<ON|OFF>           build the standalone tests (default ON)
#   --run-tests=<ON|OFF>             run ctest after building (default ON;
#                                    forced OFF when --build-tests=OFF)
#   --build-dir=<dir>                build dir (default: <repo>/_build/build)
#   --install-prefix=<dir>           install prefix (default: <repo>/dist)
#   --build-type=<type>              Release|Debug (default: Release)
#   --clean                          remove the build dir before configuring
#   -h, --help                       show this help
#
# All options also accept a separate value, e.g. --velox-root /path/to/velox.
# Extra cmake arguments can be passed directly or after `--`.
#
# Environment overrides: BUILD_DIR, INSTALL_PREFIX, CMAKE_BUILD_TYPE, JOBS
#
# Examples:
#   ./build.sh
#   ./build.sh --velox-root=/path/to/velox \
#              --velox-build-root=/path/to/velox/_build/release
#   ./build.sh --velox-root /path/to/velox --clean
#   ./build.sh --velox-root=/path/to/velox -- -DOMNI_SUBOP_BUILD_SHARED=OFF

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="${BUILD_DIR:-${ROOT}/_build}"
INSTALL_PREFIX="${INSTALL_PREFIX:-${ROOT}/dist}"
BUILD_TYPE="${CMAKE_BUILD_TYPE:-Release}"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 8)}"

BUILD_TESTS="ON"
RUN_TESTS="ON"
VELOX_ROOT=""
VELOX_BUILD_ROOT=""
VELOX_DEPENDENCY_PREFIX=""
INLINE_CORE=""
CLEAN=0
EXTRA_ARGS=()

die() {
    echo "error: $*" >&2
    exit 2
}

usage() {
    # Print the leading comment block (lines from 2 until the first blank line).
    sed -n '2,/^$/p' "$0" | sed -e 's/^# \{0,1\}//'
}

set_opt() { # $1 = option name, $2 = value
    case "$1" in
        --build-tests) BUILD_TESTS="$2" ;;
        --run-tests) RUN_TESTS="$2" ;;
        --velox-root) VELOX_ROOT="$2" ;;
        --velox-build-root) VELOX_BUILD_ROOT="$2" ;;
        --velox-dependency-prefix) VELOX_DEPENDENCY_PREFIX="$2" ;;
        --inline-core) INLINE_CORE="$2" ;;
        --build-dir) BUILD_DIR="$2" ;;
        --install-prefix) INSTALL_PREFIX="$2" ;;
        --build-type) BUILD_TYPE="$2" ;;
        *) die "unknown option: $1" ;;
    esac
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --)
            shift
            EXTRA_ARGS=("$@")
            break
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        --clean)
            CLEAN=1
            shift
            ;;
        --*=*)
            set_opt "${1%%=*}" "${1#*=}"
            shift
            ;;
        --*)
            [ "$#" -ge 2 ] || die "$1 requires a value"
            set_opt "$1" "$2"
            shift 2
            ;;
        *)
            EXTRA_ARGS+=("$1")
            shift
            ;;
    esac
done

CMAKE_ARGS=(
    -DCMAKE_BUILD_TYPE="${BUILD_TYPE}"
    -DCMAKE_INSTALL_PREFIX="${INSTALL_PREFIX}"
)

if [[ "${BUILD_TESTS}" == "OFF" ]]; then
    CMAKE_ARGS+=(-DOMNI_SUBOP_BUILD_TESTS=OFF)
    RUN_TESTS="OFF" # nothing to run when the tests are not built
fi

if [ -n "${VELOX_ROOT}" ]; then
    if [ ! -d "${VELOX_ROOT}" ]; then
        die "--velox-root directory not found: ${VELOX_ROOT}"
    fi
    CMAKE_ARGS+=(
        -DOMNI_SUBOP_BUILD_VELOX_PLUGIN=ON
        -DVELOX_ROOT="${VELOX_ROOT}"
    )
    if [ -n "${VELOX_BUILD_ROOT}" ]; then
        CMAKE_ARGS+=(-DVELOX_BUILD_ROOT="${VELOX_BUILD_ROOT}")
    fi
    if [ -n "${VELOX_DEPENDENCY_PREFIX}" ]; then
        CMAKE_ARGS+=(-DVELOX_DEPENDENCY_PREFIX="${VELOX_DEPENDENCY_PREFIX}")
    fi
fi

if [ -n "${INLINE_CORE}" ]; then
    CMAKE_ARGS+=(-DOMNI_SUBOP_VELOX_PLUGIN_INLINE_CORE="${INLINE_CORE}")
fi

# What the previous install left in the prefix, one path per line. It is taken
# back out before the new install, so that files a build no longer installs do
# not linger next to the new ones. It is read before --clean removes the build
# directory, which holds the manifest.
PREVIOUS_INSTALL_FILES=""
if [ -f "${BUILD_DIR}/install_manifest.txt" ]; then
    PREVIOUS_INSTALL_FILES="$(cat "${BUILD_DIR}/install_manifest.txt")"
fi

if [ "${CLEAN}" -eq 1 ]; then
    echo "removing build dir: ${BUILD_DIR}"
    rm -rf "${BUILD_DIR}"
fi

echo "build dir:      ${BUILD_DIR}"
echo "install prefix: ${INSTALL_PREFIX}"
echo "build type:     ${BUILD_TYPE}"
echo "run tests:      ${RUN_TESTS}"
if [ -n "${VELOX_ROOT}" ]; then
    echo "velox root:     ${VELOX_ROOT}"
fi

cmake -S "${ROOT}" -B "${BUILD_DIR}" \
    "${CMAKE_ARGS[@]}" ${EXTRA_ARGS[@]+"${EXTRA_ARGS[@]}"}
cmake --build "${BUILD_DIR}" -j"${JOBS}"
if [[ "${RUN_TESTS}" == "ON" ]]; then
    ctest --test-dir "${BUILD_DIR}" --output-on-failure
else
    echo "skipping ctest (run-tests=${RUN_TESTS})"
fi

if [ -n "${PREVIOUS_INSTALL_FILES}" ]; then
    echo "removing the files of the previous install"
    while IFS= read -r path; do
        [ -n "${path}" ] && rm -f -- "${path}"
    done <<< "${PREVIOUS_INSTALL_FILES}"
    # Directories are dropped only where this leaves them empty, so an install
    # prefix shared with other software is left untouched.
    sed -E 's#/[^/]+$##' <<< "${PREVIOUS_INSTALL_FILES}" | sort -u -r \
        | while IFS= read -r dir; do
            [ -n "${dir}" ] && rmdir -- "${dir}" 2> /dev/null || true
        done
fi

cmake --install "${BUILD_DIR}"

echo "installed to: ${INSTALL_PREFIX}"

