#!/bin/bash
# Generates a throwaway root -> intermediate -> leaf (SAN: DNS mailspring-test.invalid, IP 127.0.0.1,
# and the hosts of the harness's split-hosts DAV server) for the certificate tests and the harness's
# https fakes. No CRL/OCSP URLs, like many private CAs and AV proxies.
set -e; out="$1"; mkdir -p "$out"; cd "$out"
openssl req -x509 -sha256 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -pkeyopt ec_param_enc:named_curve -nodes -keyout root.key -out root.crt -days 2 \
  -subj "/CN=Mailspring Test Root" -addext "basicConstraints=critical,CA:TRUE" -addext "keyUsage=critical,keyCertSign,cRLSign"
openssl req -newkey ec -pkeyopt ec_paramgen_curve:P-256 -pkeyopt ec_param_enc:named_curve -nodes -keyout int.key -out int.csr -subj "/CN=Mailspring Test Intermediate"
printf "basicConstraints=critical,CA:TRUE,pathlen:0\nkeyUsage=critical,keyCertSign,cRLSign\nextendedKeyUsage=serverAuth\n" > int.ext
openssl x509 -req -sha256 -in int.csr -CA root.crt -CAkey root.key -CAcreateserial -out int.crt -days 2 -extfile int.ext
openssl req -newkey ec -pkeyopt ec_paramgen_curve:P-256 -pkeyopt ec_param_enc:named_curve -nodes -keyout leaf.key -out leaf.csr -subj "/CN=mailspring-test.invalid"
printf "basicConstraints=CA:FALSE\nkeyUsage=critical,digitalSignature\nextendedKeyUsage=serverAuth\nsubjectAltName=DNS:mailspring-test.invalid,IP:127.0.0.1,DNS:caldav.provider.test,DNS:carddav.provider.test,DNS:caldav.elsewhere.test,DNS:carddav.elsewhere.test\n" > leaf.ext
openssl x509 -req -sha256 -in leaf.csr -CA int.crt -CAkey int.key -CAcreateserial -out leaf.crt -days 2 -extfile leaf.ext
cat leaf.crt int.crt > chain.pem
