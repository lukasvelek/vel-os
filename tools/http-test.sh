#!/bin/sh
# make test's web server: QEMU runs it for each connection to 10.0.2.100:80 (guestfwd in the
# Makefile's QEMU_DEVICES) with the connection on stdin and stdout. Reads the request up to the
# empty line, then answers it.
cr=$(printf '\r')
while IFS= read -r line; do
    case "$line" in ""|"$cr") break ;; esac
done
printf 'HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\n\r\nhello from the host\n'
