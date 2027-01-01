#!/usr/bin/env bash
set -euo pipefail

: "${MMLTK_FIREFOX_CACHE_ROOT:?MMLTK_FIREFOX_CACHE_ROOT is required}"
: "${MMLTK_FIREFOX_BUILD_INPUT:?MMLTK_FIREFOX_BUILD_INPUT is required}"
: "${MMLTK_FIREFOX_BUILT_INPUT:?MMLTK_FIREFOX_BUILT_INPUT is required}"
: "${MMLTK_FIREFOX_MACH:?MMLTK_FIREFOX_MACH is required}"
: "${MMLTK_TRACED_COMMAND:?MMLTK_TRACED_COMMAND is required}"
: "${MMLTK_JOBS:?MMLTK_JOBS is required}"

: "${MMLTK_WORKSPACE_GRAPHICS_ABI:?MMLTK_WORKSPACE_GRAPHICS_ABI is required}"
export MMLTK_WORKSPACE_GRAPHICS_ABI

## Set release code generation parallelism from the wrapper's job allocation.
export CARGO_PROFILE_RELEASE_CODEGEN_UNITS="${MMLTK_JOBS}"

## Inventory of files required before a cached browser build is reusable.
runtime_manifest="$(dirname -- "${BASH_SOURCE[0]}")/firefox_runtime_files.txt"
## Firefox distribution tree whose contents will be packaged into the desktop runtime.
runtime_root="${MMLTK_FIREFOX_CACHE_ROOT}/obj-minimal-opt/dist/firefox"
## Return failure when any required runtime path is absent.
runtime_complete() {
    local required_path
    while IFS= read -r required_path; do
        [[ -e "${runtime_root}/${required_path}" ]] || return 1
    done < "${runtime_manifest}"
}

## Process-private receipt path used to update the successful input identity atomically.
next_built_input="${MMLTK_FIREFOX_BUILT_INPUT}.next.$$"
## Discard an incomplete receipt on exit while preserving the last successful build identity.
cleanup_next_built_input() {
    rm -f -- "${next_built_input}"
}
trap cleanup_next_built_input EXIT
{
    cat -- "${MMLTK_FIREFOX_BUILD_INPUT}"
    sha256sum -- "${runtime_manifest}" | cut -d' ' -f1
    sha256sum -- "${MMLTK_WORKSPACE_GRAPHICS_ABI}" | cut -d' ' -f1
} > "${next_built_input}"

if [[ -f "${MMLTK_FIREFOX_BUILT_INPUT}" ]] \
    && cmp -s -- "${next_built_input}" \
        "${MMLTK_FIREFOX_BUILT_INPUT}" \
    && runtime_complete; then
    exit 0
fi

"${MMLTK_TRACED_COMMAND}" --tool run-traced-command -- firefox_build \
    "${MMLTK_FIREFOX_MACH}" build \
        --jobs "${MMLTK_JOBS}" \
        --priority normal
"${MMLTK_FIREFOX_MACH}" mmltk-stage-runtime \
    --runtime-manifest "${runtime_manifest}"

mv -f -- "${next_built_input}" "${MMLTK_FIREFOX_BUILT_INPUT}"
trap - EXIT
