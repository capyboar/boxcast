#!/bin/sh
set -eu
DIR="${1:-certs}"
mkdir -p "$DIR"
openssl req -x509 -newkey rsa:2048 -sha256 -days 3650 -nodes \
	-keyout "$DIR/key.pem" -out "$DIR/cert.pem" \
	-subj "/CN=boxcast"
echo "wrote $DIR/cert.pem and $DIR/key.pem"
