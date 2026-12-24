#!/bin/sh
# M57a: vcluster's jobs, files, cache and lost nodes, on this machine: four "nodes" are folders, and no SSH is involved.
# tools/cluster-test.sh does it with virtual machines. usage: cluster-local-test.sh
set -eu
cd "$(dirname "$0")/.."
t=$(mktemp -d) v=$t/vcluster
trap 'rm -rf "$t"' EXIT
cc -Wall -Wextra -O1 -g -fsanitize=address,undefined -fno-sanitize-recover -Iuser/monocypher user/vcluster.c user/monocypher/monocypher.c -o "$v"
mkdir -p "$t/a" "$t/b" "$t/c" "$t/d" "$t/work"
export VCLUSTER_DIR="$t" HOME="$t/home" ASAN_OPTIONS=detect_leaks=0 # a program that ends soon frees little
export VCLUSTER_SSH="[ ! -e $t/\$1.off ] || exit 1; HOME=$t/\$1; export HOME; exec $v serve"
printf 'a x\nb x\nc x\nd x\n' > "$t/nodes"
cd "$t/work"
fail() { echo "cluster-local-test: FAILED: $1"; exit 1; }
half=$(($(nproc) / 2 + 1)) # so a node takes one of these at a time

"$v" nodes | grep -c "Linux" | grep -qx 4 || fail "nodes"
for i in $(seq 40); do echo "$i" > in$i; done
"$v" run -c $half -i 'in{}' -i 'in{}=sub/copy' -o 'out/{}' sh -c 'sleep 0.1; pwd; read x < in{}; echo $((x * x)) > "$TMPDIR/tmp"; mkdir out; cat tmp sub/copy > out/{}' -- $(seq 40) > dirs || fail "40 jobs"
for i in $(seq 40); do [ "$(cat out/$i)" = "$(printf '%s\n%s' $((i * i)) $i)" ] || fail "result $i"; done
for n in a b c d; do grep -q "^$t/$n/jobs/" dirs || fail "node $n got nothing"; done
[ -z "$(ls "$t"/?/jobs "$t"/?/running | grep '^[0-9]')" ] || fail "something is left behind"
[ "$(cat "$t"/?/store/* | sort -n | uniq | wc -l)" = 40 ] || fail "the store"

# a node that goes away in the middle: its jobs are done elsewhere
(sleep 1; touch "$t/b.off"; pkill -f "^$v serve" || true) &
"$v" run -c $half -o 'z{}' sh -c 'sleep 0.4; echo {} > z{}' -- $(seq 12) 2> lost || fail "a lost node: $(cat lost)"
for i in $(seq 12); do [ "$(cat z$i)" = "$i" ] || fail "result $i after a node was lost"; done
grep -q "went away" lost || fail "nobody was lost"
wait; rm "$t/b.off"

# what is refused, and what fails
! "$v" run -i /etc/passwd true 2> /dev/null || fail "a file outside the folder"
! "$v" run -i 'in1=../x' true 2> /dev/null || fail "a name outside the folder"
! "$v" run -o ../x sh -c 'echo > ../x' 2> /dev/null || fail "a result outside the folder"
"$v" run sh -c 'echo said; exit 3' > said 2> why && fail "a failing job"
grep -q said said && grep -q "(3)" why || fail "what a failing job said"
! "$v" run -o none true 2> /dev/null || fail "a result that was not made"
! "$v" run -n no-such-program true 2> /dev/null || fail "a program no node has"
! "$v" run -m 64 sh -c 'head -c 200000000 /dev/zero | tail' > /dev/null 2>&1 || fail "a job over its memory"
printf 'job 1 0 1 0 1 \nin %064d 644 3 ../../evil\narg 4\ntrue\n' 0 | HOME=$t/a "$v" serve | grep -q "bad file name" || fail "a node takes a name outside"

# the cache
"$v" run --cache -i in1 -o c1 sh -c 'date +%N > c1; echo made' > /dev/null; cp c1 first; rm c1
"$v" run --cache -i in1 -o c1 sh -c 'date +%N > c1; echo made' | grep -q made && cmp -s c1 first || fail "the cache"
echo other > in1
"$v" run --cache -i in1 -o c1 sh -c 'date +%N > c1; echo made' > /dev/null; ! cmp -s c1 first || fail "the cache with another file"
echo "cluster-local-test: passed"
