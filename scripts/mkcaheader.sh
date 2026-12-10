#!/usr/bin/env bash
#
# Connects to the given HTTPS host, verifies its certificate using
# the build host's OpenSSL trust store, follows the certificate
# issuer chain to a self-signed root CA, and generates a C header.
#
# Output format:
#
#   #define HTTPS_HOST "example.com"
#   #define HTTPS_CA_CERT ...
#
# usage:
#   mkcaheader.sh <host> [outfile]
#

set -euo pipefail

PROGNAME=$(basename -- "$0")
MAX_CHAIN_DEPTH=10


usage()
{
    printf "usage: %s <host> [outfile]\n" "$PROGNAME" >&2
    exit 1
}


error()
{
    printf "%s: %s\n" "$PROGNAME" "$*" >&2
    exit 1
}


#
# Return RFC2253-normalized subject/issuer names.  Using the same
# name format for both lets us compare them directly.
#
cert_subject()
{
    openssl x509 \
        -in "$1" \
        -noout \
        -subject \
        -nameopt RFC2253 |
        sed 's/^subject=//'
}


cert_issuer()
{
    openssl x509 \
        -in "$1" \
        -noout \
        -issuer \
        -nameopt RFC2253 |
        sed 's/^issuer=//'
}


#
# Return success if $2 is an issuer of $1.
#
# -partial_chain is important here because the candidate issuer may
# itself be an intermediate rather than a self-signed root.
#
cert_is_issuer()
{
    local child="$1"
    local candidate="$2"

    #
    # First check that the names agree.  This avoids trying openssl
    # verify against every certificate unnecessarily.
    #
    [[ "$(cert_issuer "$child")" == "$(cert_subject "$candidate")" ]] ||
        return 1

    #
    # Then verify the actual cryptographic relationship and CA
    # constraints.  Treat candidate as the temporary trust anchor;
    # -partial_chain permits it to be an intermediate.
    #
    openssl verify \
        -partial_chain \
        -trusted "$candidate" \
        "$child" \
        >/dev/null 2>&1
}


#
# Check arguments.
#
[[ $# -lt 1 || $# -gt 2 ]] && usage

HOST="$1"
OUTFILE="${2:-}"


#
# Check required utilities before creating anything.
#
for cmd in openssl curl awk sed mktemp; do
    command -v "$cmd" >/dev/null 2>&1 ||
        error "required command not found: $cmd"
done


#
# Each invocation gets its own private temporary directory.
#
# This allows multiple builds, possibly for different HTTPS hosts,
# to run concurrently without sharing temporary certificate files.
#
TEMP_DIR=$(mktemp -d "${TMPDIR:-/tmp}/mkcaheader.XXXXXXXXXX")

CHAIN_FILE="${TEMP_DIR}/presented-chain.txt"
VERIFY_LOG="${TEMP_DIR}/verify.log"
TEMP_OUTFILE="${TEMP_DIR}/https_ca_cert.h"

#
# If an output file is requested, DEST_TMP will later refer to a
# temporary file in the destination directory.  Keeping that file
# in the destination filesystem allows the final mv to be atomic.
#
DEST_TMP=""


cleanup()
{
    if [[ -n "${DEST_TMP:-}" ]]; then
        rm -f -- "$DEST_TMP" >/dev/null 2>&1 || true
    fi

    rm -rf -- "$TEMP_DIR" >/dev/null 2>&1 || true
}


trap cleanup EXIT
trap 'exit 1' HUP INT TERM


#
# Fetch the certificate chain presented by the server.
#
# Unlike the original script, certificate verification is enabled:
#
#   -verify_return_error
#       Abort if OpenSSL cannot establish a trusted certificate chain.
#
#   -verify_hostname
#       Ensure the certificate is actually valid for HOST.
#
# OpenSSL uses its configured default CA file/directory/store.
#
if ! openssl s_client \
        -connect "${HOST}:443" \
        -servername "$HOST" \
        -verify_hostname "$HOST" \
        -verify_return_error \
        -showcerts \
        </dev/null \
        >"$CHAIN_FILE" \
        2>"$VERIFY_LOG"
then
    printf "%s: TLS certificate verification failed for %s\n" \
        "$PROGNAME" "$HOST" >&2

    if [[ -s "$VERIFY_LOG" ]]; then
        cat "$VERIFY_LOG" >&2
    fi

    exit 1
fi


#
# Extract every PEM certificate returned by the server into its own
# file.  Do not assume that the certificates form a verified chain
# or that they are necessarily sufficient to reach the root.
#
awk -v dir="$TEMP_DIR" '
    /-----BEGIN CERTIFICATE-----/ {
        ++n
        file = sprintf("%s/presented-%02d.pem", dir, n)
        in_cert = 1
    }

    in_cert {
        print > file
    }

    /-----END CERTIFICATE-----/ {
        close(file)
        in_cert = 0
    }
' "$CHAIN_FILE"


#
# Build a Bash array containing the presented certificates.
#
shopt -s nullglob
PRESENTED_CERTS=("${TEMP_DIR}"/presented-*.pem)
shopt -u nullglob

(( ${#PRESENTED_CERTS[@]} > 0 )) ||
    error "no certificates returned by ${HOST}"


#
# Make sure all extracted files really contain X.509 certificates.
#
for cert in "${PRESENTED_CERTS[@]}"; do
    openssl x509 -in "$cert" -noout >/dev/null 2>&1 ||
        error "invalid certificate returned by ${HOST}"
done


#
# The first certificate returned by a TLS server is the end-entity
# (leaf) certificate.  Start there and follow its issuer chain.
#
CERT="${PRESENTED_CERTS[0]}"
ROOT_CERT=""

declare -A SEEN_CERTS


for (( depth = 0; depth < MAX_CHAIN_DEPTH; ++depth )); do

    SUBJECT=$(cert_subject "$CERT")
    ISSUER=$(cert_issuer "$CERT")

    printf "%s: certificate: %s\n" \
        "$PROGNAME" "$SUBJECT" >&2

    #
    # Protect against a malformed/cyclic certificate chain.
    #
    FINGERPRINT=$(
        openssl x509 \
            -in "$CERT" \
            -noout \
            -fingerprint \
            -sha256
    )

    if [[ -n "${SEEN_CERTS[$FINGERPRINT]+x}" ]]; then
        error "cycle detected while following certificate chain"
    fi

    SEEN_CERTS["$FINGERPRINT"]=1


    #
    # A root certificate is self-issued.  Do not rely solely on the
    # subject == issuer test: also verify its self-signature.
    #
    if [[ "$SUBJECT" == "$ISSUER" ]]; then

        if ! openssl verify \
                -check_ss_sig \
                -CAfile "$CERT" \
                "$CERT" \
                >/dev/null 2>&1
        then
            error "self-issued certificate does not have a valid self-signature"
        fi

        ROOT_CERT="$CERT"
        break
    fi


    NEXT_CERT=""


    #
    # First see whether the issuer is already among the certificates
    # presented by the server.
    #
    for candidate in "${PRESENTED_CERTS[@]}"; do

        [[ "$candidate" == "$CERT" ]] && continue

        if cert_is_issuer "$CERT" "$candidate"; then
            NEXT_CERT="$candidate"
            break
        fi
    done


    #
    # Servers normally omit the root CA.  If the issuer was not in
    # the presented chain, obtain its certificate using the current
    # certificate's Authority Information Access "CA Issuers" URI.
    #
    if [[ -z "$NEXT_CERT" ]]; then

        mapfile -t ISSUER_URLS < <(
            openssl x509 \
                -in "$CERT" \
                -noout \
                -text |
            sed -n \
                's/^[[:space:]]*CA Issuers - URI:\(.*\)$/\1/p' |
            tr -d '\r'
        )

        (( ${#ISSUER_URLS[@]} > 0 )) ||
            error "no CA Issuers URI found for ${SUBJECT}"


        issuer_number=0

        for issuer_url in "${ISSUER_URLS[@]}"; do

            issuer_number=$((issuer_number + 1))

            printf "%s: fetching issuer: %s\n" \
                "$PROGNAME" "$issuer_url" >&2

            RAW_CERT="${TEMP_DIR}/issuer-${depth}-${issuer_number}.bin"
            PEM_CERT="${TEMP_DIR}/issuer-${depth}-${issuer_number}.pem"


            #
            # CA Issuers URIs are commonly HTTP rather than HTTPS.
            # This is safe because the downloaded certificate must
            # subsequently verify the signature on CERT.
            #
            # Restrict curl to HTTP/HTTPS even if redirects occur.
            #
            if ! curl \
                    --fail \
                    --silent \
                    --show-error \
                    --location \
                    --proto '=http,https' \
                    --proto-redir '=http,https' \
                    --output "$RAW_CERT" \
                    "$issuer_url"
            then
                continue
            fi


            #
            # AIA issuer certificates are commonly DER encoded, but
            # some servers return PEM.  Accept either.
            #
            if openssl x509 \
                    -inform DER \
                    -in "$RAW_CERT" \
                    -out "$PEM_CERT" \
                    2>/dev/null
            then
                :
            elif openssl x509 \
                    -inform PEM \
                    -in "$RAW_CERT" \
                    -out "$PEM_CERT" \
                    2>/dev/null
            then
                :
            else
                continue
            fi


            #
            # Do not accept the downloaded certificate merely because
            # its subject name looks right.  Verify that it actually
            # issued/signed the current certificate.
            #
            if cert_is_issuer "$CERT" "$PEM_CERT"; then
                NEXT_CERT="$PEM_CERT"
                break
            fi

        done


        [[ -n "$NEXT_CERT" ]] ||
            error "could not obtain a valid issuer for ${SUBJECT}"
    fi


    CERT="$NEXT_CERT"
done


[[ -n "$ROOT_CERT" ]] ||
    error "root CA not found within ${MAX_CHAIN_DEPTH} certificates"


printf "%s: root CA: %s\n" \
    "$PROGNAME" "$(cert_subject "$ROOT_CERT")" >&2


#
# Escape HOST for use in a C string.
#
C_HOST="${HOST//\\/\\\\}"
C_HOST="${C_HOST//\"/\\\"}"


#
# Generate the complete header in our private temporary directory.
#
{
    echo "#pragma once"
    echo ""
    printf '#define HTTPS_HOST "%s"\n' "$C_HOST"
    echo ""
    echo "#define HTTPS_CA_CERT \\"

    #
    # Escape backslashes/quotes and append "\n\" to every PEM line
    # except the final END CERTIFICATE line.
    #
    sed \
        -e 's/\\/\\\\/g' \
        -e 's/"/\\"/g' \
        -e '/END CERTIFICATE/! s/$/\\n\\/' \
        -e '1s/^/"/' \
        -e '/END CERTIFICATE/ s/$/"/' \
        "$ROOT_CERT"

    echo ""

} >"$TEMP_OUTFILE"


#
# Save to OUTFILE if supplied, otherwise write the generated header
# to stdout.
#
if [[ -n "$OUTFILE" ]]; then

    OUTDIR=$(dirname -- "$OUTFILE")
    OUTBASE=$(basename -- "$OUTFILE")

    mkdir -p -- "$OUTDIR"

    #
    # Create the final temporary file in the output directory itself.
    # The subsequent mv is therefore an atomic rename, even when /tmp
    # and the build directory are on different filesystems.
    #
    DEST_TMP=$(
        mktemp "${OUTDIR}/.${OUTBASE}.XXXXXXXXXX"
    )

    cp -- "$TEMP_OUTFILE" "$DEST_TMP"

    mv -f -- "$DEST_TMP" "$OUTFILE"
    DEST_TMP=""

else
    cat "$TEMP_OUTFILE"
fi