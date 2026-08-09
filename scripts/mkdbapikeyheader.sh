#!/usr/bin/env bash

# 
# to given output file, or stdout if no file given.
# Output format is C #define strings to be included in C source.
#
# #define SUMP_DB_API_KEY <api key>
#

set -euo pipefail

PROGNAME=$(basename $0)

usage() {
    printf "usage: ${PROGNAME} <API key> [outfile]\n" 2>&1
    exit 1
}

[[ $# -lt 1 ]] && usage

SUMP_DB_API_KEY="$1"
OUTFILE=""
# save API key as a generated header file
[[ $# -eq 2 ]] && OUTFILE="$2"

MYPID="$$"
TEMP_OUTFILE="/tmp/SSID_${MYPID}_OUT"
{
  echo "#pragma once"
  echo ""
  echo "#define SUMP_DB_API_KEY \"${SUMP_DB_API_KEY}\""
  echo ""
} >${TEMP_OUTFILE}

# Save to OUTFILE if given, or write to stdout otherwise.
if [ -n "${OUTFILE}" ]; then
  OUTDIR=$(dirname ${OUTFILE})
  # create directory in OUTFILE pathname if necessary
  [[ -d "${OUTDIR}" ]] || mkdir -p "${OUTDIR}"
  mv -f "${TEMP_OUTFILE}" "${OUTFILE}" 
else
  cat "${TEMP_OUTFILE}"
  rm -f "${TEMP_OUTFILE}" >/dev/null 2>&1
fi

