#!/bin/sh
# make test-chromium: VEL OS with a larger disk installs the package chromium with vpkg; it draws a page, opens a
# window and a file dialog on the desktop, doesn't start without its sandbox's helper, and is gone after vpkg remove.
# usage: chromium-test.sh <disk image> <OVMF.fd> <the repository's key> <the package's directory>
set -eu
name=chromium port=7967 mb=3072
. tools/package-vm.sh

timeout 900 ssh $opts -p $port user@127.0.0.1 dash > "$dir/out" 2>&1 <<'END' || { cat "$dir/out"; fail "a command failed"; }
set -e
export HOME=/home/user
cd
app=/compat/linux/opt/chromium
echo user | sudo vpkg install chromium
ls -ldn $app/chrome-sandbox $app
page() { timeout 240 chromium --headless --virtual-time-budget=20000 --dump-dom "$1" 2> errors || { cat errors; exit 1; }; }
page 'data:text/html,<body><script>document.write(6 * 7 + " drawn in a sandbox")</script>'
END

# on the desktop, where it needs more of its files than a page without a window does: it has to live until timeout stops it (124)
press u s e r ret; sleep 2; press u s e r ret
timeout 300 ssh $opts -p $port user@127.0.0.1 dash >> "$dir/out" 2>&1 <<'END' &
export HOME=/home/user
cd
i=0; until WM_SOCKET=$(ls /tmp/wm-*.sock 2> /dev/null); do i=$((i + 1)); [ $i -lt 30 ] || { echo "no desktop"; exit 1; }; sleep 1; done
export WM_SOCKET
timeout 110 chromium about:blank > errors 2>&1
echo "the window: $?"
grep -m 1 -o "Could not find the icon 'user-home" errors # GTK's words when the dialog opens: the package has no icons for it
END
window=$!
sleep 75; press ctrl-o
wait $window || true

timeout 900 ssh $opts -p $port user@127.0.0.1 dash >> "$dir/out" 2>&1 <<'END' || { cat "$dir/out"; fail "a command failed"; }
set -e
export HOME=/home/user
cd
app=/compat/linux/opt/chromium
echo user | sudo chmod u-s $app/chrome-sandbox
if chromium --headless --dump-dom about:blank; then echo "it runs without its sandbox"; exit 1; fi
# nor would it by itself, so the page above was drawn in the sandbox
if linux /opt/chromium/chromium --headless --dump-dom about:blank > errors 2>&1; then echo "it runs without its sandbox"; exit 1; fi
grep -m 1 -o 'Rather than run without sandboxing' errors || { cat errors; exit 1; }
echo user | sudo vpkg remove chromium
[ ! -e $app ] && [ ! -e /usr/bin/chromium ] && [ ! -e /usr/share/apps/chromium ] && echo "all of it is gone"
END
cat "$dir/out"
for want in '^-rwsr-xr-x .* 0 .*chrome-sandbox' '^drwxr-xr-x .* 0 .*chromium$' '42 drawn in a sandbox' '^the window: 124' '^Could not find the icon' 'its sandbox is not installed' '^Rather than run without sandboxing' '^all of it is gone'; do
	grep -q "$want" "$dir/out" || fail "no $want"
done
grep -aE 'KERNEL PANIC|init killed' "$log" && fail "something died"
echo "make test-chromium: passed"
