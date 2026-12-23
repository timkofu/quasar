#!/usr/bin/env bash
# Installs the pinned Clang/LLVM that Quasar is built with and prints its bin/
# directory on stdout (everything else goes to stderr), so a caller can do:
#
#   export PATH="$(tools/setup-toolchain.sh):${PATH}" CC=clang CXX=clang++
#
# Why not apt: distribution repositories lag behind, and the build needs
# Clang 23 for C++26 plus its sanitizer runtimes. The official release tarball
# is the one source that is identical on every machine, so CI and a developer
# get the same compiler.
#
# Only what the build uses is extracted: the compiler, lld, the sanitizer
# runtimes and headers under lib/clang, and llvm-symbolizer for readable
# sanitizer reports. That is roughly 600 MB instead of the 4 GB tarball
# contents, which keeps the CI cache small. clang-format and clang-tidy are not
# included; CI installs them from PyPI at the same version.
#
# Environment:
#   QUASAR_TOOLCHAIN_DIR  install location (default ~/.cache/quasar/llvm-<version>)
#   QUASAR_LLVM_URL       download URL, e.g. an internal mirror; the checksum
#                         below must still match.
set -euo pipefail

readonly LLVM_VERSION="23.1.8"
readonly LLVM_SHA256="086f7f95f2273575072ad9adaabb5336eaa81ea3a9636543c08ef956de4e3d9e"
readonly DEFAULT_URL="https://github.com/llvm/llvm-project/releases/download/llvmorg-${LLVM_VERSION}/LLVM-${LLVM_VERSION}-Linux-X64.tar.xz"

url="${QUASAR_LLVM_URL:-${DEFAULT_URL}}"
dest="${QUASAR_TOOLCHAIN_DIR:-${HOME}/.cache/quasar/llvm-${LLVM_VERSION}}"

# A previous run (or a CI cache hit) already left a working install.
if [[ -x "${dest}/bin/clang" ]]; then
  echo "Clang ${LLVM_VERSION} already installed in ${dest}" >&2
  echo "${dest}/bin"
  exit 0
fi

work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

echo "Downloading ${url}" >&2
curl --fail --silent --show-error --location --retry 5 --retry-delay 5 \
  --output "${work}/llvm.tar.xz" "${url}"

# Verify before extracting anything from the archive.
echo "${LLVM_SHA256}  ${work}/llvm.tar.xz" | sha256sum --check --status || {
  echo "Checksum mismatch for the downloaded LLVM archive." >&2
  exit 1
}

# Extract into a scratch directory and move it into place at the end, so an
# interrupted run never leaves a half-populated ${dest} that looks installed.
mkdir -p "${work}/out"
tar --extract --xz --file "${work}/llvm.tar.xz" --directory "${work}/out" \
  --strip-components=1 --wildcards \
  '*/bin/clang' '*/bin/clang++' '*/bin/clang-[0-9]*' \
  '*/bin/lld' '*/bin/ld.lld' '*/bin/llvm-symbolizer' '*/lib/clang/*'

mkdir -p "$(dirname "${dest}")"
rm -rf "${dest}"
mv "${work}/out" "${dest}"

"${dest}/bin/clang++" --version >&2
echo "${dest}/bin"
