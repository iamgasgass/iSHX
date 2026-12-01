#!/bin/bash
# Tests for the rootshell-compatible WASM runtime (rsw_runtime.c), on macOS
# or Linux, without an iPhone: a host harness stands in for the app.
#
#   1. rsw_selftest.wasm: OSC 777/52 filtering, the file sandbox (no escape),
#      and the stop on listening to siboot's hand-off port 61207.
#   2. siboot-pair.wasm (the real one): it parses ifconfig.txt, announces
#      itself (the mDNS packet becomes an advertise call with the right
#      records), listens, survives a stray connection, writes its log after
#      three, and stops cleanly on SIGINT.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
WASM="$HERE/../../ISHX/WASM"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }

${CC:-cc} -O2 -Wall -Wextra -Wno-unused-parameter -Werror -I"$WASM" -c "$WASM/rsw_runtime.c" -o "$OUT/rsw.o"
${CC:-cc} -O2 -w -I"$WASM" -I"$WASM/wasm3" -o "$OUT/harness" "$HERE/rsw_harness.c" "$OUT/rsw.o" "$WASM"/wasm3/*.c -lm -lpthread

# 1. self test (with a local TLS echo server for tls_connect_host)
openssl req -x509 -newkey rsa:2048 -nodes -subj /CN=localhost -days 1 \
  -keyout "$OUT/key.pem" -out "$OUT/cert.pem" >/dev/null 2>&1
python3 - "$OUT" <<'PY' &
import socket, ssl, sys
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); ctx.load_cert_chain(sys.argv[1] + "/cert.pem", sys.argv[1] + "/key.pem")
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(("127.0.0.1", 48443)); s.listen(1)
c, _ = s.accept(); t = ctx.wrap_socket(c, server_side=True)
t.sendall(b"pong:" + t.recv(64)); t.close()
PY
TLS_PID=$!
sleep 1
mkdir "$OUT/box1" && cd "$OUT/box1"
"$OUT/harness" "$HERE/rsw_selftest.wasm" > out.txt 2> err.txt || fail "selftest exit $?"
kill $TLS_PID 2>/dev/null || true
grep -q '\[host\] OPENURL http://127.0.0.1:46510/' err.txt || fail "OSC 1337 OpenURL not opened"
grep -q 'OPENURL file:' err.txt && fail "a file: URL must not be opened"
grep -q '1337;OpenURL' out.txt && fail "OSC 1337 leaked to the terminal"
grep -q '^timeout(-1)=8$' out.txt || fail "set_recv_timeout(-1) must be EBADF (iLoader X's version check)"
grep -q '^bonjour=73$' out.txt || fail "bonjour_lookup result"
grep -q '\[host\] FS c .iloaderx (dir)' err.txt || fail "mkdir not reported"
grep -q '\[host\] FS c .iloaderx/live$' err.txt || fail "file creation not reported"
grep -q '\[host\] FS m .iloaderx/live -> .iloaderx/live2' err.txt || fail "rename not reported"
grep -q '\[host\] FS r .iloaderx/live2' err.txt || fail "unlink not reported"
grep -q '^tls=0$' out.txt || { cat out.txt err.txt; fail "tls_connect_host"; }
grep -q '^tls-reply=pong:ping$' out.txt || fail "TLS round trip"
grep -q '\[host\] NOTIFY Title here | Body 123' err.txt || fail "OSC 777 not turned into a notification"
grep -q '\[host\] COPY 5 bytes' err.txt || fail "OSC 52 not turned into a copy"
grep -q '777;notify' out.txt && fail "OSC 777 leaked to the terminal"
grep -q 'plain .*bold.* after' out.txt || fail "plain text lost around an OSC"
grep -q 'window title' out.txt || fail "other OSCs must pass through"
grep -q '^open=0$' out.txt || fail "sub/../note.txt should open"
grep -q '^escape=2$' out.txt || fail "../escape.txt must be EACCES"
[ ! -e "$OUT/escape.txt" ] || fail "a file escaped the sandbox"
grep -q '^written by wasm$' note.txt || fail "file contents"
grep -q '^abs=0$' out.txt || fail "/note.txt is the sandbox root"
grep -q '^prestat4=8$' out.txt || fail "only one preopen"
grep -q 'iSHX stop message' out.txt || fail "no stop on port 61207"
grep -q 'NOT REACHED' out.txt && fail "the program ran past listen(61207)"
grep -q 'exit=0' err.txt || fail "stop should exit 0"
echo "ok - selftest"

# 2. siboot-pair.wasm
PAIR="$HERE/../../ISHX/Resources/siboot-pair.wasm"
mkdir "$OUT/box2" && cd "$OUT/box2"
printf 'en0: flags=8863<UP,BROADCAST,SMART,RUNNING,SIMPLEX,MULTICAST> mtu 1500\n\tinet 192.168.1.42 netmask 0xffffff00 broadcast 192.168.1.255\n' > ifconfig.txt
PORT=$((50000 + RANDOM % 9000))
"$OUT/harness" "$PAIR" --plain --port $PORT < /dev/null > out.txt 2> err.txt &
PID=$!
for _ in $(seq 1 40); do grep -q 'Waiting for Settings' out.txt 2>/dev/null && break; sleep 0.25; done
grep -q 'Waiting for Settings' out.txt || { cat out.txt err.txt; fail "siboot-pair did not reach Settings"; }
grep -q "ADVERTISE instance=.* type=_remotepairing-pairable-host._tcp port=$PORT txt=\[name=siboot\]" err.txt \
    || { cat err.txt; fail "announcement not bridged"; }
grep -q 'from 192.168.1.42' out.txt || fail "address from ifconfig.txt"
python3 - "$PORT" <<'PY'
import socket, sys, time
s = socket.create_connection(("127.0.0.1", int(sys.argv[1]))); s.send(b"x"); time.sleep(0.3); s.close()
PY
for _ in $(seq 1 20); do grep -q 'closed before asking for a code' out.txt && break; sleep 0.25; done
grep -q 'closed before asking for a code' out.txt || fail "stray connection"
kill -INT $PID
wait $PID || true
grep -q 'WITHDRAW' err.txt || fail "no withdraw on stop"
grep -q 'exit=130' err.txt || fail "stop should exit 130"
echo "ok - siboot-pair.wasm"

# 3. iLoader X for rootshell (iamgasgass/iLoaderX, rootshell/): the latest
#    release's iloaderx.wasm starts, reports its build and sets up its
#    command, as in rootshell. Skipped when it can't be downloaded.
mkdir "$OUT/box3" && cd "$OUT/box3"
ILX="${ILOADERX_WASM:-}"
if [ -z "$ILX" ] && curl -fsSL -o "$OUT/iloaderx.wasm" https://github.com/iamgasgass/iLoaderX/releases/latest/download/iloaderx.wasm 2>/dev/null; then
  ILX="$OUT/iloaderx.wasm"
fi
if [ -n "$ILX" ]; then
  "$OUT/harness" "$ILX" --version < /dev/null > out.txt 2> err.txt || fail "iloaderx --version"
  grep -q 'iLoaderX build' out.txt || fail "iloaderx --version output"
  "$OUT/harness" "$ILX" install < /dev/null > out.txt 2> err.txt || true
  grep -q 'iloaderx()' .rootshellrc || { cat out.txt err.txt; fail "iloaderx install wrote no function"; }
  grep -q '\[host\] FS c .rootshellrc' err.txt || fail ".rootshellrc not reported to the guest file list"
  echo "ok - iloaderx.wasm"
else
  echo "skip - iloaderx.wasm (no download)"
fi
