#!/usr/bin/env bash
# DaveCC driver for the Bazel cc_toolchain.
# - Sets DAVECC_LIB_DIR when sibling lib/ is present (-dynamic links).
# - Accepts Bazel's -MD/-MF (DaveCC has no depfiles) and writes a stub .d.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
if [[ -d "${HERE}/lib" ]]; then
  export DAVECC_LIB_DIR="${HERE}/lib"
fi

args=()
depfile=""
obj=""
src=""
while [[ $# -gt 0 ]]; do
  case "$1" in
    -MD)
      shift
      ;;
    -MF)
      depfile="${2:-}"
      shift 2
      ;;
    -o)
      obj="${2:-}"
      args+=("$1" "$2")
      shift 2
      ;;
    -c)
      args+=("$1")
      shift
      if [[ $# -gt 0 ]]; then
        src="$1"
        args+=("$1")
        shift
      fi
      ;;
    *)
      args+=("$1")
      shift
      ;;
  esac
done

"${HERE}/davecc" "${args[@]}"

if [[ -n "${depfile}" ]]; then
  mkdir -p "$(dirname "${depfile}")"
  if [[ -n "${obj}" && -n "${src}" ]]; then
    printf '%s: %s\n' "${obj}" "${src}" >"${depfile}"
  else
    printf '\n' >"${depfile}"
  fi
fi
