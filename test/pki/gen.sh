#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
# Throwaway PKI for tests. Usage: gen.sh <outdir> [server-SANs]
# ca, server, client: the good chain. wrong-ca, wrong-client: an unrelated CA and a client it signed.
# wrong-host: signed by the good CA for another name. sys-ca, sys-server: a CA for the system store test
# (SSL_CERT_FILE) and a server it signed. v4-only: signed by the good CA for 127.0.0.1 but not ::1.
# bracket: signed by the good CA for the name "[", which libwebsockets checks for any IPv6 address.
# rsa-server: the server names on an RSA key, for cipher suite tests. rx-test: only DNS:rx.test, which the
# DNS tests resolve to 127.0.0.1. Never commit the output.
set -eu
out=${1:?usage: gen.sh <outdir> [server-SANs]}
san=${2:-DNS:localhost,IP:127.0.0.1,IP:::1}
umask 077
mkdir -p "$out"
cd "$out"

key() {
  case $1 in
    rsa-*) openssl genpkey -quiet -algorithm RSA -pkeyopt rsa_keygen_bits:2048 -out "$1.key" ;;
    *) openssl genpkey -quiet -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out "$1.key" ;;
  esac
}

ca() { # name
  key "$1"
  openssl req -x509 -new -key "$1.key" -days 7 -subj "/CN=$1" -out "$1.crt" \
    -addext basicConstraints=critical,CA:TRUE -addext keyUsage=critical,keyCertSign,cRLSign
}

leaf() { # name issuer usage SANs
  key "$1"
  openssl req -x509 -new -key "$1.key" -days 7 -subj "/CN=$1" -out "$1.crt" -CA "$2.crt" -CAkey "$2.key" \
    -addext basicConstraints=critical,CA:FALSE -addext keyUsage=critical,digitalSignature \
    -addext "extendedKeyUsage=$3" -addext "subjectAltName=$4"
}

ca ca
ca wrong-ca
ca sys-ca
leaf server ca serverAuth "$san"
leaf wrong-host ca serverAuth DNS:wrong.invalid
leaf v4-only ca serverAuth DNS:localhost,IP:127.0.0.1
leaf rsa-server ca serverAuth "$san"
leaf bracket ca serverAuth "DNS:["
leaf rx-test ca serverAuth DNS:rx.test
leaf client ca clientAuth DNS:client
leaf wrong-client wrong-ca clientAuth DNS:client
leaf sys-server sys-ca serverAuth "$san"
chmod 644 ./*.crt
