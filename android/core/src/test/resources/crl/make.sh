#!/usr/bin/env bash
#
# OpenMCX Licence Information : AGPL-3.0-or-later
#

# Makes the test-only CA, certificates and CRLs of CrlTest (TS 33.310 clauses 6.1a, 6.1.3a and 6.3.1), valid for 100
# years: ca.crt and other-ca.crt (another key under the same name); leaf.crt (CN crl.test, CRL distribution point http://crl.test/ca.crl) and
# leaf-nodp.crt (no distribution point), both of ca; the CRLs of ca, DER: valid.crl (empty), revoked.crl (lists
# leaf.crt), v1.crl (version 1), delta.crl (a delta CRL), sha1.crl (signed with SHA-1); other.crl, other-ca's.
# Run in this directory; the keys are not kept.
set -euo pipefail
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
ca="-newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -days 36500 -addext basicConstraints=critical,CA:TRUE,pathlen:0 -addext keyUsage=critical,keyCertSign,cRLSign"
openssl req -x509 $ca -subj '/O=OpenMCX test/CN=CRL test CA' -keyout "$work/ca.key" -out ca.crt
openssl req -x509 $ca -subj '/O=OpenMCX test/CN=CRL test CA' -keyout "$work/other.key" -out other-ca.crt
for name in leaf leaf-nodp; do
  openssl req -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -subj "/O=OpenMCX test/CN=crl.test" \
    -keyout "$work/$name.key" -out "$work/$name.csr"
  printf '%s\n' 'subjectAltName=DNS:crl.test' 'keyUsage=critical,digitalSignature' 'extendedKeyUsage=serverAuth' \
    > "$work/$name.ext"
  [ "$name" = leaf ] && echo 'crlDistributionPoints=URI:http://crl.test/ca.crl' >> "$work/$name.ext"
  openssl x509 -req -in "$work/$name.csr" -CA ca.crt -CAkey "$work/ca.key" -set_serial "0x$(openssl rand -hex 8)" \
    -days 36500 -extfile "$work/$name.ext" -out "$name.crt"
done
crl() { # crl NAME CA-KEY CA-CERT [options...]
  local name=$1 key=$2 cert=$3 db="$work/db-$1"
  shift 3
  mkdir -p "$db" && : > "$db/index.txt"
  printf '[ca]\ndefault_ca = t\n[t]\ndatabase = %s\ndefault_md = sha256\ndefault_crl_days = 36500\n' "$db/index.txt" \
    > "$db/cnf"
  [ "${VERSION:-2}" = 2 ] && { echo 01 > "$db/crlnumber"; echo "crlnumber = $db/crlnumber" >> "$db/cnf"; }
  [ -n "${EXT:-}" ] && printf 'crl_extensions = ext\n[ext]\n%s\n' "$EXT" >> "$db/cnf"
  [ -n "${REVOKE:-}" ] && openssl ca -config "$db/cnf" -keyfile "$key" -cert "$cert" -revoke "$REVOKE"
  openssl ca -config "$db/cnf" -keyfile "$key" -cert "$cert" -gencrl "$@" -out "$db/crl.pem"
  openssl crl -in "$db/crl.pem" -outform DER -out "$name.crl"
}
crl valid "$work/ca.key" ca.crt
REVOKE=leaf.crt crl revoked "$work/ca.key" ca.crt
VERSION=1 crl v1 "$work/ca.key" ca.crt
EXT='2.5.29.27 = critical,DER:02:01:01' crl delta "$work/ca.key" ca.crt
crl sha1 "$work/ca.key" ca.crt -md sha1
crl other "$work/other.key" other-ca.crt
