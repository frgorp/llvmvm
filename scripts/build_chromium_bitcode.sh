#!/usr/bin/env bash
# Build Chromium as unlinked LLVM bitcode objects for llvmvm.
#
# Usage:
#   CHROMIUM_SRC=/path/to/chromium/src ./scripts/build_chromium_bitcode.sh [target ...]
#
# Environment variables:
#   CHROMIUM_SRC      Path to Chromium src/ checkout (default: $HOME/chromium/src)
#   CHROMIUM_OUT_DIR  Output directory name relative to CHROMIUM_SRC (default: out/LlvmVm)
#   DEPOT_TOOLS       Optional path to depot_tools containing gn/autoninja
#
# Default targets if none specified: base_unittests chrome

set -euo pipefail

CHROMIUM_SRC="${CHROMIUM_SRC:-${HOME}/chromium/src}"
CHROMIUM_OUT_DIR="${CHROMIUM_OUT_DIR:-out/LlvmVm}"

if [[ -n "${DEPOT_TOOLS:-}" ]]; then
  export PATH="${DEPOT_TOOLS}:${PATH}"
fi

if [[ ! -d "${CHROMIUM_SRC}" ]]; then
  echo "ERROR: Chromium source tree not found at ${CHROMIUM_SRC}" >&2
  echo "Set CHROMIUM_SRC=/path/to/chromium/src and re-run." >&2
  exit 1
fi

if ! command -v gn >/dev/null 2>&1 || ! command -v autoninja >/dev/null 2>&1; then
  echo "ERROR: gn and autoninja not found in PATH." >&2
  echo "Add depot_tools to PATH or set DEPOT_TOOLS=/path/to/depot_tools." >&2
  exit 1
fi

TARGETS=("$@")
if [[ ${#TARGETS[@]} -eq 0 ]]; then
  TARGETS=(base_unittests chrome)
fi

FULL_OUT="${CHROMIUM_SRC}/${CHROMIUM_OUT_DIR}"
mkdir -p "${FULL_OUT}"

ARGS_FILE="${FULL_OUT}/args.gn"
cat > "${ARGS_FILE}" <<'EOF'
# Chromium LLVM bitcode build configuration for llvmvm
is_debug = false
is_component_build = false
use_thin_lto = true
thin_lto_enable_optimizations = false
is_cfi = false
use_allocator_shim = false
use_partition_alloc_as_malloc = false
enable_backup_ref_ptr_support = false
symbol_level = 1
ozone_platform_wayland = false
EOF

cd "${CHROMIUM_SRC}"

echo "==> Running gn gen ${CHROMIUM_OUT_DIR}"
gn gen "${CHROMIUM_OUT_DIR}"

echo "==> Building targets: ${TARGETS[*]}"
autoninja -C "${CHROMIUM_OUT_DIR}" "${TARGETS[@]}"

echo "==> Build complete for: ${TARGETS[*]} in ${FULL_OUT}"
