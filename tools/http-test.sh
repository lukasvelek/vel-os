#!/bin/sh
# make test's web server: QEMU runs it for each connection to 10.0.2.100:80 (guestfwd in the
# Makefile's QEMU_DEVICES) with the connection on stdin and stdout, in the repository's top
# directory. Reads the request up to the empty line, then answers it: files under /repo/ (make
# repo's packages) and /test-repo/ (make test's) from build/, anything else with a greeting.
cr=$(printf '\r')
request=
while IFS= read -r line; do
    case "$line" in ""|"$cr") break ;; esac
    [ -n "$request" ] || request=$line
done
path=$(echo "$request" | cut -d' ' -f2)
case "$path" in
*..*) printf 'HTTP/1.0 404 Not Found\r\n\r\n' ;;
/repo/*|/test-repo/*)
    if [ -f "build$path" ]; then
        printf 'HTTP/1.0 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: %s\r\n\r\n' "$(wc -c < "build$path")"
        cat "build$path"
    else
        printf 'HTTP/1.0 404 Not Found\r\n\r\n'
    fi ;;
*) printf 'HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\n\r\nhello from the host\n' ;;
esac
