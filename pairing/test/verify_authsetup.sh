#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Checks what authsetup_probe wrote: the MFi certificate (PKCS#7 DER, or a bare X.509) and the decrypted RSA signature over
# SHA-1 (MFi protocol 2) or SHA-256 of (receiver key | our key). Prints the recovered block's tail and which digest it holds.
#   verify_authsetup.sh OUTDIR
set -euo pipefail
D=${1:?outdir}
cd "$D"
if openssl pkcs7 -inform DER -in cert.der -print_certs -out cert.pem 2>/dev/null && grep -q BEGIN cert.pem; then
    echo "certificate: PKCS#7 container"
elif openssl x509 -inform DER -in cert.der -out cert.pem 2>/dev/null; then
    echo "certificate: bare X.509"
else
    echo "certificate: not parsed by openssl"; exit 1
fi
openssl x509 -in cert.pem -noout -subject -issuer -dates 2>/dev/null | sed 's/serialNumber=[^,/]*/serialNumber=<masked>/'
openssl x509 -in cert.pem -noout -pubkey > pub.pem
echo "key: $(openssl pkey -pubin -in pub.pem -noout -text 2>/dev/null | head -1)"
openssl pkeyutl -verifyrecover -pubin -inkey pub.pem -in sig.bin -pkeyopt rsa_padding_mode:none -out rec.bin 2>/dev/null \
    || openssl rsautl -verify -raw -pubin -inkey pub.pem -in sig.bin -out rec.bin
d1=$(xxd -p digest-sha1.bin | tr -d '\n')
d2=$(xxd -p digest-sha256.bin | tr -d '\n')
rec=$(xxd -p rec.bin | tr -d '\n')
case "$rec" in
    *"$d1") echo "RESULT: signature verifies over SHA-1(receiver key | our key)" ;;
    *"$d2") echo "RESULT: signature verifies over SHA-256(receiver key | our key)" ;;
    *) echo "RESULT: no match; recovered block starts ${rec:0:16} and ends ${rec: -40}" ; exit 1 ;;
esac
echo "padding head: ${rec:0:8} (0001ff.. = PKCS#1 v1.5)"
