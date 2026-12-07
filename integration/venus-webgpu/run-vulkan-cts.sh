#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

if (( $# != 5 )); then
    printf 'Usage: %s DEQP_VK ARCHIVE_DIR ICD_JSON CASELIST OUTPUT_DIR\n' "$0" >&2
    exit 2
fi

runner=$(realpath -e -- "$1")
archive=$(realpath -e -- "$2")
icd=$(realpath -e -- "$3")
caselist=$(realpath -e -- "$4")
if [[ ! -f $runner || ! -x $runner || ! -d $archive || ! -f $icd || ! -s $caselist ]]; then
    printf '%s\n' 'Expected a runnable CTS binary, resource directory, ICD, and nonempty case list.' >&2
    exit 2
fi

mkdir -- "$5"
output=$(realpath -e -- "$5")
command=(
    "$runner"
    "--deqp-archive-dir=$archive"
    "--deqp-caselist-file=$caselist"
    "--deqp-log-filename=$output/TestResults.qpa"
    "--deqp-log-images=disable"
    "--deqp-log-shader-sources=disable"
)

# Restrict loader discovery to the ICD under test. Preserve the session's
# device view and Wayland environment.
unset VK_ICD_FILENAMES VK_ADD_DRIVER_FILES
export VK_DRIVER_FILES="$icd"
{
    printf 'VK_DRIVER_FILES=%q ' "$icd"
    printf '%q ' "${command[@]}"
    printf '\n'
    sha256sum -- "$runner" "$icd" "$caselist"
} >"$output/invocation.txt"

"${command[@]}" 2>&1 | tee "$output/console.log"
