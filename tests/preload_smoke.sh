#!/usr/bin/env bash
# Runs real programs with segalloc replacing malloc (LD_PRELOAD) and checks that their
# output matches a run with the system allocator.
set -euo pipefail
LIB=$(realpath "${1:-build/libsegalloc.so}")
fail=0

run() {
    local name=$1; shift
    local expected actual
    expected=$("$@" 2>&1) || { echo "skip  $name (fails without segalloc)"; return; }
    if actual=$(LD_PRELOAD=$LIB "$@" 2>&1) && [ "$actual" == "$expected" ]; then
        echo "ok    $name"
    else
        echo "FAIL  $name"
        fail=1
    fi
}

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
seq 1 200000 | awk '{ print ($1 * 7919) % 100003 }' > "$tmp/numbers.txt"

run "ls -la /usr/bin"        ls -la /usr/bin
run "sort 200k lines"        sort -n "$tmp/numbers.txt"
run "awk aggregation"        awk '{ s[$1 % 97] += $1 } END { for (k in s) n++; print n }' "$tmp/numbers.txt"
run "grep"                   grep -c 7 "$tmp/numbers.txt"
if command -v python3 >/dev/null; then
    run "python3 dicts and lists" python3 -c '
d = {i: str(i) * 3 for i in range(300000)}
l = [list(range(i % 50)) for i in range(100000)]
print(len(d), sum(len(x) for x in l))'
    run "python3 threads" python3 -c '
import threading
out = []
def work(k):
    out.append(sum(len(str(i) * 5) for i in range(100000 + k)))
ts = [threading.Thread(target=work, args=(k,)) for k in range(8)]
[t.start() for t in ts]; [t.join() for t in ts]
print(sorted(out))'
fi
if command -v gcc >/dev/null; then
    printf '#include <stdio.h>\nint main(void){puts("compiled");return 0;}\n' > "$tmp/hello.c"
    run "gcc compiles a program" bash -c "gcc '$tmp/hello.c' -o '$tmp/hello' && '$tmp/hello'"
fi
exit $fail
