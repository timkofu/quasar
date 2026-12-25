#!/usr/bin/env bash
# Builds a debug, free-threaded CPython for the tests and prints the path of its
# interpreter on stdout (everything else goes to stderr), so a caller can do:
#
#   cmake --preset asan -DPython_EXECUTABLE="$(tools/setup-debug-python.sh)"
#
# Why: the deoptimizer writes interpreter frames by hand. A debug build
# (--with-pydebug) checks them with the interpreter's own assertions and poisons
# freed memory, so a malformed frame or a lost reference fails where it happens
# instead of crashing somewhere else later. Prebuilt CPythons are release
# builds, hence the build from source.
#
# Needs git, make, a C compiler and the headers of OpenSSL and zlib (pip cannot
# run without those two).
#
# Environment:
#   QUASAR_DEBUG_PYTHON_DIR  install location
#                            (default ~/.cache/quasar-cpython/<version>-debug)
set -euo pipefail

readonly VERSION="3.15.3"
# What the tag points at, so that a moved tag cannot change what gets built.
readonly COMMIT="3c3c05ec04b647b404a16fc93ec6ab8bd2e1e2d3"

dest="${QUASAR_DEBUG_PYTHON_DIR:-${HOME}/.cache/quasar-cpython/${VERSION}-debug}"
python="${dest}/bin/python3"

# A previous run (or a CI cache hit) already left a working install.
if [[ -x "${python}" ]]; then
  echo "Debug CPython ${VERSION} already installed in ${dest}" >&2
  echo "${python}"
  exit 0
fi
if [[ -e "${dest}" ]]; then
  echo "${dest} exists but holds no interpreter; remove it and retry." >&2
  exit 1
fi

work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

git -c advice.detachedHead=false clone --quiet --depth 1 \
  --branch "v${VERSION}" https://github.com/python/cpython "${work}/src" >&2
if [[ "$(git -C "${work}/src" rev-parse HEAD)" != "${COMMIT}" ]]; then
  echo "The v${VERSION} tag no longer points at ${COMMIT}." >&2
  exit 1
fi

(
  mkdir "${work}/build"
  cd "${work}/build"
  ../src/configure --quiet --disable-gil --with-pydebug --prefix="${dest}"
  make --silent --jobs="$(nproc)"
  # Missing headers only skip a module; fail here rather than at the first pip.
  ./python -c 'import ssl, zlib'
  # Installed into a scratch directory and moved into place at the end, so an
  # interrupted run never leaves a half-populated ${dest} that looks installed.
  make --silent install DESTDIR="${work}/root"
) >&2

mkdir -p "$(dirname "${dest}")"
mv "${work}/root${dest}" "${dest}"

"${python}" -VV >&2
echo "${python}"
