#!/usr/bin/env bash
# DaveCC driver for the Bazel cc_toolchain.
# - Sets DAVECC_LIB_DIR when sibling lib/ is present (-dynamic links).
# - -MD/-MF are handled by davecc, which lists every included header in the
#   depfile so Bazel rebuilds objects when a header changes.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
if [[ -d "${HERE}/lib" ]]; then
  export DAVECC_LIB_DIR="${HERE}/lib"
fi

exec "${HERE}/davecc" "$@"
