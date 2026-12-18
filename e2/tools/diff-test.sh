#!/bin/sh
# Run the same command through this implementation and through qemu, and report
# any difference in what the program produced.
#
# This is the cheapest way to find where the two disagree: an identical result
# over many commands is evidence that a whole subsystem agrees, and a difference
# points at exactly one place to look.
#
# Only read-only commands are used. jqemu is not chrooted, so anything that
# writes a file would have the two implementations see different contents and
# produce a meaningless comparison.
#
#   tools/diff-test.sh [BUSYBOX] [rune]
set -u
BUSYBOX=${1:-/tmp/bbs/bin/busybox.static}
RUNE=${2:-./tools/rune}
ROOT=/tmp/alpine-root
# Overridable so two runs can proceed concurrently: the applet directory is created and
# populated, and two processes doing that at once race over the same path. verify-all.sh
# runs the static and dynamic suites in parallel and gives each its own.
DT_APPLETS=${DT_APPLETS:-/tmp/dt-applets}
# Cases whose difference is understood. Keep this list short and each entry explained; it
# exists so a known gap stays visible instead of being deleted to keep the suite green.
# Every case now agrees with qemu. This list existed for the awk popen case, which was the last known
# difference; it went away when clone(CLONE_VM|CLONE_VFORK) started handing its stack to the child.
# Kept as an empty string rather than removed, so the machinery is there when something needs it.
DT_EXPECTED_DIFF=''
known=0

# Refuse to run without the pieces, rather than comparing a subset and reporting a
# smaller number. Without this, a missing root filesystem produced "25 same" instead of
# 182 - and the documentation check then reported the docs as out of date, pointing at
# the wrong thing entirely.
if [ ! -d "$ROOT" ]; then
    echo "diff test: $ROOT not found - the guest root filesystem is required" >&2
    echo "           (see docs/E2-BACKEND.md for how it is set up)" >&2
    exit 2
fi
if [ ! -x "$BUSYBOX" ]; then
    echo "diff test: $BUSYBOX not found - the static busybox is required" >&2
    exit 2
fi
if [ ! -x "$RUNE" ]; then
    echo "diff test: $RUNE not found - run 'make' in e2/ first" >&2
    exit 2
fi

# The fixture lives in both places: the guest root for this implementation, and
# the host root for qemu, which only remaps the loader path.
# The guest's /tmp is a writable directory of its own now, because the root is read-only on a device.
# This suite used to rely on <root>/tmp being writable, which is exactly the assumption that broke
# there - so the fixtures go to all three places: the harness's directory, the root it used to use,
# and the host /tmp that qemu reads.
E2_TMP_DIR="${TMPDIR:-/tmp}/e2-tmp"
mkdir -p "$E2_TMP_DIR" 2>/dev/null || true
for f in "$E2_TMP_DIR" /tmp/alpine-root/tmp /tmp; do
    printf 'a 1\nb 2\na 3\n' > "$f/dta" 2>/dev/null || true
    printf 'abc\ndef\nghi\n' > "$f/dtb" 2>/dev/null || true
    printf '  spaced  \n\ttab\n' > "$f/dtc" 2>/dev/null || true
done

cat > /tmp/dtsh 2>/dev/null <<'SCRIPT'
count=0
for f in /tmp/dta /tmp/dtb; do
    if [ -f "$f" ]; then count=$((count + 1)); fi
done
echo "files=$count"
sum=0
for i in 1 2 3 4 5; do sum=$((sum + i)); done
echo "sum=$sum"
square() { echo $(( $1 * $1 )); }
echo "sq=$(square 7)"
echo hello | tr a-z A-Z
printf '%s\n' a b c | wc -l
case x in x) echo matched;; esac
while [ "$#" -gt 0 ]; do echo "arg=$1"; shift; done
SCRIPT
cp /tmp/dtsh "$E2_TMP_DIR/dtsh" 2>/dev/null || true
cp /tmp/dtsh "$E2_TMP_DIR/dtsh" 2>/dev/null || true
cp /tmp/dtsh /tmp/alpine-root/tmp/dtsh 2>/dev/null || true
cat > /tmp/dtbig 2>/dev/null <<'BIGSCRIPT'
set -e
mkdir -p /tmp/dtwork && cd /tmp/dtwork
printf 'name,score\nalice,90\nbob,75\ncarol,88\n' > s.csv
tail -n +2 s.csv | sort -t, -k2 -n -r > sorted.txt
echo "top: $(head -1 sorted.txt | cut -d, -f1)"
total=$(tail -n +2 s.csv | cut -d, -f2 | awk '{s+=$1} END{print s}')
count=$(tail -n +2 s.csv | wc -l)
echo "avg: $((total / count))"
grep -c 'a' s.csv
for n in $(tail -n +2 s.csv | cut -d, -f1); do echo "hi $n"; done
cd /tmp && rm -rf dtwork
echo done
BIGSCRIPT
cp /tmp/dtbig "$E2_TMP_DIR/dtbig" 2>/dev/null || true
cp /tmp/dtbig /tmp/alpine-root/tmp/dtbig 2>/dev/null || true
# qemu's -L names a loader; it is not a chroot. A PATH lookup inside the guest
# therefore resolves to the HOST's binaries, so `sh -c "sed"` ran GNU sed on one side
# and busybox on the other - two different programs. Both sides are now pointed at a
# directory of links to one static busybox, which the host can execute directly (no
# loader needed) and which this backend resolves under the guest root.
DT_STATIC="${3:-/tmp/bbs/bin/busybox.static}"
# chroot gives qemu the same filesystem view as the interpreter. It needs root and a
# /tmp/qemu inside the guest root, so it is used only when both are present.
DT_CHROOT=0
DT_STATIC_IN=/tmp/busybox-dt
if [ -x "$ROOT/tmp/qemu" ] && [ "$(id -u)" = "0" ]; then
    if cp "$DT_STATIC" "$ROOT$DT_STATIC_IN" 2>/dev/null; then
        chmod +x "$ROOT$DT_STATIC_IN" 2>/dev/null
        DT_CHROOT=1
    fi
fi
if [ -x "$DT_STATIC" ]; then
    rm -rf "$DT_APPLETS" "$ROOT${DT_APPLETS}"
    mkdir -p "$DT_APPLETS" "$ROOT${DT_APPLETS}"
    "$RUNE" "$DT_STATIC" busybox --list 2>/dev/null | while read -r app; do
        [ -z "$app" ] && continue
        ln -sf "$DT_STATIC" "$DT_APPLETS/$app" 2>/dev/null
        ln -sf "$DT_STATIC" "$ROOT${DT_APPLETS}/$app" 2>/dev/null
    done
    # The applet directory comes first, so a busybox applet always wins over the host
    # tool of the same name. Tools the harness itself needs (timeout, env) still
    # resolve, and an applet busybox does not have falls through to the same host
    # binary on both sides - which keeps the comparison fair.
    DT_PATH="$DT_APPLETS:/bin:/usr/bin"
else
    DT_PATH="/bin:/usr/bin:/sbin:/usr/sbin"
fi
cat > /tmp/dts 2>/dev/null <<'STRESS'
set -e
cd /tmp && rm -rf dtst && mkdir dtst && cd dtst
i=0
while [ $i -lt 20 ]; do
  i=$((i + 1))
  echo "item$i $((i * 3))"
done > data.txt
echo "lines: $(wc -l < data.txt)"
echo "sum: $(awk '{s+=$2} END{print s}' data.txt)"
echo "max: $(sort -k2 -n data.txt | tail -1 | cut -d' ' -f2)"
echo "even: $(awk '$1 ~ /2$/ {c++} END{print c+0}' data.txt)"
first=$(head -1 data.txt | cut -d' ' -f1)
case "$first" in
  item*) echo "prefix ok" ;;
  *) echo "prefix bad" ;;
esac
upper=$(echo "$first" | tr a-z A-Z)
echo "upper: $upper"
echo "len: ${#upper}"
cd /tmp && rm -rf dtst
echo done
STRESS
cp /tmp/dts "$E2_TMP_DIR/dts" 2>/dev/null || true
cp /tmp/dts /tmp/alpine-root/tmp/dts 2>/dev/null || true
# Fixtures for find/grep: created in both roots, so qemu (not chrooted) sees the
# same tree this backend does.
for r in "$E2_TMP_DIR/dtfind" /tmp/dtfind "$ROOT/tmp/dtfind"; do
    rm -rf "$r"; mkdir -p "$r/a" "$r/b"
    echo 1 > "$r/a/x.txt"; echo 2 > "$r/b/y.txt"
done
cat > /tmp/dther 2>/dev/null <<'OUTER'
cat <<EOF
hello
world
EOF
cat <<'EOF'
raw $HOME text
EOF
cat <<-EOF
	indented
	EOF
wc -l <<EOF
a
b
EOF
while read -r l; do echo "[$l]"; done <<EOF
x
y
EOF
cat <<EOF | wc -l
p
q
EOF
OUTER
cp /tmp/dther "$E2_TMP_DIR/dther" 2>/dev/null || true
cp /tmp/dther /tmp/alpine-root/tmp/dther 2>/dev/null || true
cat > /tmp/dtf 2>/dev/null <<'WRAP'
f() { return 7; }; f; echo "ret=$?"
g() { local v=inner; echo "$v"; }; g
case abc in
  a*) echo "prefix" ;;
  *) echo "other" ;;
esac
case x in
  [0-9]) echo digit ;;
  [a-z]) echo letter ;;
esac
i=0; until [ $i -ge 3 ]; do i=$((i+1)); done; echo "until=$i"
for w in "a b" c; do echo "w=$w"; done
printf '%s\n' one two three | while read -r l; do echo "<$l>"; done
x=5; [ $x -gt 3 ] && [ $x -lt 10 ] && echo range
echo $((0x10 + 010))
WRAP
cp /tmp/dtf "$E2_TMP_DIR/dtf" 2>/dev/null || true
cp /tmp/dtf /tmp/alpine-root/tmp/dtf 2>/dev/null || true
cat > /tmp/dtj 2>/dev/null <<'WRAP'
sleep 0.01 & wait; echo "waited=$?"
sleep 0.01 & p=$!; wait $p; echo "waitedpid=$?"
( echo bg ) & wait
# Background jobs finish in whatever order the scheduler picks, so their output is
# sorted before comparison - otherwise the case measures scheduling luck rather than
# behaviour.
for i in 1 2 3; do ( echo "sub$i" ) >> /tmp/dtjout & done; wait; sort /tmp/dtjout; rm -f /tmp/dtjout
true && echo and || echo or
! false && echo negated
WRAP
cp /tmp/dtj "$E2_TMP_DIR/dtj" 2>/dev/null || true
cp /tmp/dtj /tmp/alpine-root/tmp/dtj 2>/dev/null || true
cat > /tmp/dt-rp.sh 2>/dev/null <<'WRAP'
cd /tmp && rm -rf dtrp && mkdir dtrp && cd dtrp
for i in $(seq 1 30); do
  printf 'user%02d,%d,%s\n' $i $((i * 7 % 13)) "$([ $((i % 3)) -eq 0 ] && echo active || echo idle)"
done > data.csv
echo "== head =="
head -2 data.csv
echo "== active count =="
grep -c ',active$' data.csv
echo "== max score =="
cut -d, -f2 data.csv | sort -n | tail -1
echo "== avg =="
cut -d, -f2 data.csv | awk '{s+=$1} END{printf "%.2f\n", s/NR}'
echo "== top 3 users =="
sort -t, -k2 -nr data.csv | head -3 | cut -d, -f1
echo "== by status =="
cut -d, -f3 data.csv | sort | uniq -c | sort -nr
cd /tmp && rm -rf dtrp
echo done
WRAP
cp /tmp/dt-rp.sh "$E2_TMP_DIR/dt-rp.sh" 2>/dev/null || true
cp /tmp/dt-rp.sh /tmp/alpine-root/tmp/dt-rp.sh 2>/dev/null || true
cat > /tmp/dtar 2>/dev/null <<'WRAP'
echo $((2147483647 + 1))
echo $((9223372036854775807))
echo $((-9223372036854775807 - 1))
echo $((10 / 3)) $((10 % 3)) $((-10 / 3)) $((-10 % 3))
echo $((2 ** 10))
echo $((1 << 30))
echo $((1024 >> 3))
echo $((~0))
echo $((5 & 3)) $((5 | 3)) $((5 ^ 3))
echo $((1 == 1)) $((1 != 1))
echo $((0x7fffffff + 1))
WRAP
cp /tmp/dtar "$E2_TMP_DIR/dtar" 2>/dev/null || true
cp /tmp/dtar /tmp/alpine-root/tmp/dtar 2>/dev/null || true
cat > /tmp/dtu 2>/dev/null <<'WRAP'
printf 'héllo\n' | wc -c
printf 'héllo\n' | wc -l
printf '世界\n' | wc -c
printf '世界\n' | cut -c1-3 | od -An -c
printf 'a\tb\n' | expand | od -An -c
printf 'ＡＢ\n' | od -An -tx1
echo 'ñ' | tr 'ñ' 'n' | od -An -c
printf '%s\n' '①' '②' | wc -l
WRAP
cp /tmp/dtu "$E2_TMP_DIR/dtu" 2>/dev/null || true
cp /tmp/dtu /tmp/alpine-root/tmp/dtu 2>/dev/null || true
rm -rf /tmp/dtfs /tmp/alpine-root/tmp/dtfs "$E2_TMP_DIR/dtfs"
mkdir -p /tmp/dtfs /tmp/alpine-root/tmp/dtfs "$E2_TMP_DIR/dtfs"
cat > /tmp/dtfs.sh 2>/dev/null <<'WRAP'
cd /tmp/dtfs 2>/dev/null || { cd /tmp && rm -rf dtfs && mkdir dtfs && cd dtfs; }
echo a > 'file with spaces.txt'
echo b > 'quote"inside.txt'
mkdir -p a/b/c/d/e
echo deep > a/b/c/d/e/f.txt
name=$(printf 'x%.0s' $(seq 100))
echo long > "$name.txt"
ls | wc -l
find . -type f | wc -l
cat 'file with spaces.txt'
cat "./quote\"inside.txt"
cat a/b/c/d/e/f.txt
wc -c < "$name.txt"
cd /tmp && rm -rf dtfs
WRAP
cp /tmp/dtfs.sh "$E2_TMP_DIR/dtfs.sh" 2>/dev/null || true
cp /tmp/dtfs.sh /tmp/alpine-root/tmp/dtfs.sh 2>/dev/null || true
cat > /tmp/dtpf 2>/dev/null <<'WRAP'
printf '%d|%5d|%-5d|%05d\n' 42 42 42 42
printf '%s|%5s|%-5s\n' ab ab ab
printf '%x|%X|%o\n' 255 255 8
printf '%c\n' A
printf '%c%c\n' ABC DEF
printf '%e|%E\n' 1234.5 1234.5
printf '%f|%.2f|%8.3f\n' 3.14159 3.14159 3.14159
printf '%g|%G\n' 0.0001 1000000
printf '%%\n'
printf '%5.2s|\n' abcdef
printf '%+d|% d\n' 5 5
printf '%i\n' 42
WRAP
cp /tmp/dtpf "$E2_TMP_DIR/dtpf" 2>/dev/null || true
cp /tmp/dtpf /tmp/alpine-root/tmp/dtpf 2>/dev/null || true
cat > /tmp/dtex 2>/dev/null <<'WRAP'
expr 1 + 2
expr 10 - 3
expr 3 \* 4
expr 10 / 3
expr 10 % 3
expr 1 \< 2
expr 2 \<= 2
expr abc = abc
expr abc != def
expr length abcdef
expr substr abcdef 2 3
expr index abcdef cd
expr match abcdef abc
expr "a:b:c" : '.*:\([a-z]*\)'
[ 1 -eq 1 ] && echo eq
[ 2 -ne 3 ] && echo ne
[ 5 -ge 5 ] && echo ge
[ -n "x" ] && echo nonempty
[ -z "" ] && echo empty
[ "a" = "a" ] && echo streq
test -e /etc && echo exists
test ! -e /nonexistent && echo missing
WRAP
cp /tmp/dtex "$E2_TMP_DIR/dtex" 2>/dev/null || true
cp /tmp/dtex /tmp/alpine-root/tmp/dtex 2>/dev/null || true
cat > /tmp/dtre 2>/dev/null <<'WRAP'
echo abc | grep '^a'
echo abc | grep 'c$'
echo abc | grep '^abc$'
echo aaa | grep 'a\{3\}'
echo abc | grep '[abc]\{2\}'
echo 'a1b2' | grep '[0-9]'
echo 'a1b2' | grep '[^0-9]'
echo 'foo' | grep -E 'f(o)+'
echo 'foo' | grep -E 'f(o|0)+'
echo 'a.c' | grep '\.'
echo 'axc' | grep 'a.c'
echo 'AbC' | grep -i 'abc'
echo 'a b' | grep '[[:space:]]'
echo 'a1' | grep '[[:digit:]]'
echo 'ab' | grep 'a*b'
echo 'b' | grep 'a*b'
echo 'x' | sed 's/x\|y/Z/'
echo 'aab' | sed 's/a*/X/'
echo 'abc' | sed -E 's/(a)(b)/\2\1/'
echo 'aaa' | grep -c 'a'
WRAP
cp /tmp/dtre "$E2_TMP_DIR/dtre" 2>/dev/null || true
cp /tmp/dtre /tmp/alpine-root/tmp/dtre 2>/dev/null || true
cat > /tmp/dtlnk.sh 2>/dev/null <<'WRAP'
rm -rf /tmp/dtlnk; mkdir -p /tmp/dtlnk; ln -s target /tmp/dtlnk/l; ls /tmp/dtlnk | wc -l
rm -rf /tmp/dtlnk; mkdir -p /tmp/dtlnk; ln -s target /tmp/dtlnk/l; rm -rf /tmp/dtlnk; ls -d /tmp/dtlnk 2>&1
rm -rf /tmp/dtlnk; mkdir -p /tmp/dtlnk/a; ln -s ../missing /tmp/dtlnk/a/l; busybox find /tmp/dtlnk | busybox sort
WRAP
cp /tmp/dtlnk.sh "$E2_TMP_DIR/dtlnk.sh" 2>/dev/null || true
cp /tmp/dtlnk.sh /tmp/alpine-root/tmp/dtlnk.sh 2>/dev/null || true
cat > /tmp/dtalgo.sh 2>/dev/null <<'WRAP'
fib() { [ $1 -le 1 ] && echo $1 || echo $(( $(fib $(($1-1))) + $(fib $(($1-2))) )); }
echo "fib(10)=$(fib 10)"
primes=""
for n in $(busybox seq 2 40); do
  is=1
  for d in $(busybox seq 2 $((n-1))); do
    [ $((n % d)) -eq 0 ] && { is=0; break; }
  done
  [ $is -eq 1 ] && primes="$primes $n"
done
echo "primes:$primes"
for i in 3 1 2; do for j in 3 1 2; do echo "$i$j"; done; done | busybox sort | busybox head -3
n=10; s=0; while [ $n -gt 0 ]; do s=$((s+n)); n=$((n-1)); done; echo "sum=$s"
WRAP
cp /tmp/dtalgo.sh "$E2_TMP_DIR/dtalgo.sh" 2>/dev/null || true
cp /tmp/dtalgo.sh /tmp/alpine-root/tmp/dtalgo.sh 2>/dev/null || true
cat > /tmp/dtstress.sh 2>/dev/null <<'WRAP'
echo "$(echo "$(echo "$(echo deep)")")"
x=$(printf 'a%.0s' $(seq 500)); echo ${#x}
long=$(seq 200 | tr '\n' ' '); echo "$long" | wc -w
( ( ( ( echo nested ) ) ) )
echo "$(( 1 + 2 * 3 - 4 / 2 ))"
echo $(seq 50 | tail -1)
seq 100 | awk 'BEGIN{m=0} {if($1>m)m=$1} END{print "max="m}'
for i in 1 2; do for j in 3 4; do for k in 5 6; do echo "$i$j$k"; done; done; done | wc -l
WRAP
cp /tmp/dtstress.sh "$E2_TMP_DIR/dtstress.sh" 2>/dev/null || true
cp /tmp/dtstress.sh /tmp/alpine-root/tmp/dtstress.sh 2>/dev/null || true
cat > /tmp/dtreal.sh 2>/dev/null <<'WRAP'
printf 'the quick brown fox\njumps over the lazy dog\nthe fox runs\n' | tr ' ' '\n' | sort | uniq -c | sort -rn | head -3
n=0; sum=0
while read -r w; do n=$((n+1)); sum=$((sum + ${#w})); done <<EOF
alpha
beta
gamma
EOF
echo "words=$n chars=$sum avg=$((sum / n))"
printf '%s\n' "$(( (10 * sum) / n ))" | awk '{printf "%.1f\n", $1/10}' 
WRAP
cp /tmp/dtreal.sh "$E2_TMP_DIR/dtreal.sh" 2>/dev/null || true
cp /tmp/dtreal.sh /tmp/alpine-root/tmp/dtreal.sh 2>/dev/null || true
cat > /tmp/dtreal2.sh 2>/dev/null <<'WRAP'
keys="host port user"; vals="example.com 8080 admin"
set -- $vals
for k in $keys; do echo "$k=$1"; shift; done
echo "---"
printf 'INFO start\nERROR x\nINFO y\nWARN z\nERROR w\n' | awk '{c[$1]++} END{for(k in c) printf "%s=%d\n", k, c[k]}' | sort
echo "---"
printf 'bak-1\nbak-2\nbak-3\nbak-4\nbak-5\n' | sort -r | tail -3 | sort
echo "---"
printf 'a,1\nb,x\nc,3\nd\ne,5\n' | while IFS=, read -r name num; do
  case "$num" in
    ''|*[!0-9]*) echo "bad: $name=$num" ;;
    *) echo "ok: $name" ;;
  esac
done
echo "---"
printf 'x,10\nyy,2\nzzz,300\n' | awk -F, '{printf "%-4s %5s\n", $1, $2}'
echo "---"
tries=0; ok=0
while [ $tries -lt 3 ]; do tries=$((tries+1)); [ $tries -eq 2 ] && ok=1 && break; done
echo "tries=$tries ok=$ok"
WRAP
cp /tmp/dtreal2.sh "$E2_TMP_DIR/dtreal2.sh" 2>/dev/null || true
cp /tmp/dtreal2.sh /tmp/alpine-root/tmp/dtreal2.sh 2>/dev/null || true
pass=0
fail=0
# Cases where both sides failed, so agreeing proves nothing.
suspect=0
# Cases where both sides printed nothing, which proves nothing either.
empties=0
empty=
while IFS= read -r cmd; do
    [ -z "$cmd" ] && continue
    case "$cmd" in \#*) continue ;; esac
    # The harness prints its own exit line on stdout; strip it so the comparison
    # is about the program's output alone.
    # Compare the whole output. `head -8` used to truncate both sides, which hid any
    # difference past the eighth line - a test that cannot see past a point is worse
    # than a shorter one that can. The harness's own exit line and the blank line
    # before it are stripped; nothing else is.
    # Cases share the guest root's /tmp, so anything one creates is visible to the next.
    # Listing the directory before and removing what appears afterwards is cheap - one find,
    # not a 9 MB copy - and lets each case start from the same state.
    before=$(ls -A "$ROOT/tmp" 2>/dev/null | sort)
    mine=$(timeout 15 env PATH="$DT_PATH" "$RUNE" "$DT_STATIC" sh -c "$cmd" 2>&1 \
           | grep -v '^\[exit ' | sed -e :a -e '/^$/{$d;N;ba' -e '}')
    # Run qemu inside the guest root when that is possible. Without chroot it resolves
    # PATH, /proc, /etc and absolute symlinks against the host, which produced five
    # separate classes of false difference. With it, both sides see the same filesystem.
    if [ "$DT_CHROOT" = "1" ]; then
        # The same binary on both sides, addressed by its path inside the chroot. Using
        # /bin/busybox here would compare the static build against the dynamic one and
        # lose the property that makes this a fidelity test.
        theirs=$(env -i PATH="$DT_PATH" timeout 15 chroot "$ROOT" /tmp/qemu "$DT_STATIC_IN" sh -c "$cmd" 2>&1 \
               | sed -e :a -e '/^$/{$d;N;ba' -e '}')
    else
        theirs=$(env -i PATH="$DT_PATH" timeout 15 qemu-aarch64-static -L "$ROOT" "$DT_STATIC" sh -c "$cmd" 2>&1 \
               | sed -e :a -e '/^$/{$d;N;ba' -e '}')
    fi
    after=$(ls -A "$ROOT/tmp" 2>/dev/null | sort)
    for created in $(printf '%s\n' "$after" | grep -vxF "$before" 2>/dev/null); do
        rm -rf "$ROOT/tmp/$created" 2>/dev/null
    done

    # Agreement between two failures is not agreement.
    #
    # A case whose fixture never reached the guest made both backends answer "can't open", and the
    # comparison counted that as the same result - `sh /tmp/dtalgo.sh` passed that way and had never
    # run a line. Anything both sides report as an error is counted separately, so it cannot sit in
    # the "same" column looking like evidence.
    # Every line an error, not merely one of them: some cases print a failure deliberately - a
    # script that removes a directory and then lists it expects "No such file or directory" - and
    # flagging those would make the check noise nobody reads.
    all_errors() {
        [ -n "$1" ] || return 1
        printf '%s\n' "$1" | grep -qvE "can.t open|not found|No such file|Permission denied|SyntaxError|Traceback|applet not found|^$" && return 1
        return 0
    }
    # Two empty outputs agree about nothing. Some commands legitimately print nothing, so this is
    # reported rather than failed - a case whose command is `true` and a case whose command silently
    # did nothing look the same from here, and only a person can tell which it is.
    if [ -z "$mine" ] && [ -z "$theirs" ]; then
        empties=$((empties + 1))
        printf 'EMPTY [%s]\n' "$cmd"
        continue
    fi
    if all_errors "$mine" && all_errors "$theirs"; then
        suspect=$((suspect + 1))
        printf 'SUSPECT [%s]\n  both: %s\n' "$cmd" "$(printf '%s' "$mine" | head -2 | tr '\n' '|')"
        continue
    fi
    if [ "$mine" = "$theirs" ]; then
        pass=$((pass + 1))
        # Both sides empty is a pass that proves very little: a case whose command was
        # mangled into doing nothing also produces nothing on both sides. Collected and
        # reported so each one can be judged rather than trusted.
        if [ -z "$mine" ]; then
            empty="$empty
  [$cmd]"
        fi
    elif printf '%s\n' "$DT_EXPECTED_DIFF" | grep -qxF "$cmd"; then
        # A case whose difference is understood and recorded, rather than a case that was
        # quietly deleted. The count of known differences has to stay visible so this cannot
        # become a place to hide regressions.
        known=$((known + 1))
        printf 'KNOWN [%s]\n  mine: %s\n  qemu: %s\n' \
            "$cmd" "$(printf '%s' "$mine" | tr '\n' '|')" "$(printf '%s' "$theirs" | tr '\n' '|')"
    else
        fail=$((fail + 1))
        printf 'DIFF [%s]\n  mine: %s\n  qemu: %s\n' \
            "$cmd" "$(printf '%s' "$mine" | tr '\n' '|')" "$(printf '%s' "$theirs" | tr '\n' '|')"
    fi
# Cases added after the session that fixed mvn, neg, the widening add/subtract forms and the four compare
# variants: each exercises a path where a mask or an operand width was wrong.
python3 -c 'import datetime; print(datetime.datetime(2021,7,15,11,22,33).__reduce__()[1][0].hex())'
python3 -c 'import math; print(math.sumprod([1.0,2.0],[3.0,4.0]))'
python3 -c 'import math; print(math.hypot(3.0,4.0), math.dist((0.0,0.0),(3.0,4.0)))'
python3 -c 'import math; print(math.fsum([1e16,1.0,-1e16]))'
python3 -c 'import math; print(math.log2(2.0), math.pow(2.0,10.0))'
done <<'EOF'
# random was a known error for a long stretch: _random's vectorised twist used BIC with a modified
# immediate and a SIMD uxtw index, and E2 got both wrong. Now it agrees, so the case is back.
python3 -c 'import random; random.seed(7); print(random.getrandbits(32))'
python3 -c 'import random; random.seed(7); print([random.randrange(100) for _ in range(5)])'
python3 -c 'import random; random.seed(7); print(random.random())'
# C extensions: each is compiled libc-level code rather than the interpreter's own, so it exercises the
# arithmetic and memory paths that an applet never reaches.
python3 -c 'import hashlib; print(hashlib.sha256(b"abc").hexdigest()[:16], hashlib.md5(b"abc").hexdigest()[:8])'
python3 -c 'import zlib; d=b"hello world"*20; print(len(zlib.compress(d, 9)), len(zlib.decompress(zlib.compress(d, 9))))'
python3 -c 'import binascii; print(binascii.hexlify(b"\x00\xff\x10"), binascii.crc32(b"abc"))'
python3 -c 'import struct; print(struct.pack("<ifd", 1, 2.5, 3.25).hex())'
python3 -c 'import struct; print(struct.unpack(">qQ", struct.pack(">qQ", -2, 2**63+5)))'
# os-level calls that the interpreter drives itself: stat sizes, directory listing order, and the few
# process facts a program can observe about itself.
python3 -c 'import os; s=os.stat("/bin/sh"); print(s.st_size > 0, oct(s.st_mode & 0o777))'
python3 -c 'import os; print(sorted(os.listdir("/"))[:4])'
python3 -c 'import os; print(os.getpid() > 0, os.getppid() >= 0)'
python3 -c 'import os, sys; print(os.path.exists("/bin/busybox"), os.path.isdir("/tmp"))'
python3 -c 'import os; print(os.readlink("/bin/sh") if os.path.islink("/bin/sh") else "not-a-link")'
python3 -c 'import os; fd=os.open("/tmp/dt-size-probe", os.O_CREAT|os.O_WRONLY|os.O_TRUNC); os.write(fd, b"hi"); os.close(fd); print(os.stat("/tmp/dt-size-probe").st_size); os.unlink("/tmp/dt-size-probe")'
# popen is covered by the filesystem suite, not here: these programs run correctly by hand and
# through sh -c, but the harness's own quoting of $cmd mangles the nested quotes, so a case here
# would fail for a reason that has nothing to do with the interpreter.
awk 'BEGIN{ while (("printf \"1\\n2\\n3\\n\"" | getline v) > 0) s += v; print s }'
awk 'BEGIN{ "echo hello world" | getline line; print length(line) }'
printf '%08x\n' 3735928559
printf '%5.2f\n' 3.14159
awk 'BEGIN{printf "%d %d %d\n", 7/2, -7/2, 7%3}'
seq 1 12 | awk '{s+=$1} END{print s}'
cat /tmp/dta
wc -l /tmp/dta
head -2 /tmp/dta
tail -1 /tmp/dta
sort /tmp/dta
sort -r /tmp/dta
sort -k2 -n /tmp/dta
sort -u /tmp/dta
awk '{print $2}' /tmp/dta
awk '$1=="a"' /tmp/dta
awk 'END{print NR}' /tmp/dta
awk '{s+=$2} END{print s}' /tmp/dta
awk 'NR>1 {print $1}' /tmp/dta
awk '{print length($0)}' /tmp/dtb
grep a /tmp/dta
grep -c a /tmp/dta
grep -v a /tmp/dta
grep -n b /tmp/dta
grep -E '[ab]' /tmp/dta
sed s/a/X/ /tmp/dta
sed -n 2p /tmp/dta
sed /a/d /tmp/dta
sed 's/\(a\)/[\1]/' /tmp/dta
tr a-z A-Z < /tmp/dta
cut -d" " -f2 /tmp/dta
cut -c2 /tmp/dtb
paste -s /tmp/dta
uniq /tmp/dta
tac /tmp/dta
nl /tmp/dta
rev /tmp/dtb
fold -w2 /tmp/dtb
md5sum /tmp/dta
cksum /tmp/dta
base64 /tmp/dta
od -c /tmp/dta
xxd /tmp/dta
cat -A /tmp/dtc
expr 3 + 4
expr abc : 'a.c'
expr 5 % 2
seq 3
seq 2 5
printf '%05.2f\n' 3.14159
echo $((7/2)) $((7%2)) $((2**8))
echo abc | rev
echo a b c | awk '{print NF, $NF}'
printf 'x\n' | tr x y
echo test | wc -c
awk 'BEGIN{print int(3.9), int(-3.9), int(0.5)}'
awk 'BEGIN{print 7%3, 7%2, -7%3}'
awk 'BEGIN{printf "%d %d\n", 7/2, 8/2}'
awk 'BEGIN{x="5"; print x+1, x*2}'
awk 'BEGIN{print substr("hello", 2, 3), length("hello")}'
awk 'BEGIN{s="a,b,c"; n=split(s,p,","); print n, p[1], p[3]}'
awk 'BEGIN{print toupper("ab"), tolower("CD")}'
awk 'BEGIN{printf "%s|%5s|%-5s|\n", "x", "y", "z"}'
awk 'BEGIN{printf "%o %x %X\n", 8, 255, 255}'
awk 'BEGIN{print index("hello","ll"), match("abc", /b/)}'
awk 'BEGIN{print sprintf("%.3f", 1/3)}'
awk 'BEGIN{a["k"]=1; a["j"]=2; for (i in a) print i, a[i]}'
awk 'BEGIN{print (1<2), (2<1)}'
awk 'BEGIN{print length()}'
awk 'NR==2 {print $0}' /tmp/dta
awk '{print NR": "$0}' /tmp/dta
awk 'END{print NR, NF}' /tmp/dta
sh /tmp/dtsh alpha beta
printf '%s\n' a b c | sed -n '$p'
echo 'a b' | awk '{print NF}'
printf 'x\ny\n' | sed 's/^/>/'
echo abc | sed 's/\(a\)\(b\)/\2\1/'
printf '1\n2\n3\n' | awk 'NR==2{print}'
echo 'a:b:c' | cut -d: -f2-
printf 'abc' | od -An -c
echo test | tr 'a-z' 'A-Z'
printf 'z\nb\na\n' | sort | tr '\n' ' '
echo 5 | awk '{printf "%03d\n", $1}'
printf 'a b\n' | awk '{print $NF}'
echo abcdef | sed 's/./X/g'
printf 'b\na\n' | sort | uniq -c
echo 3.7 | awk '{print int($1)}'
printf 'aXbXc\n' | tr 'X' '\n' | wc -l
echo 'Hello World' | cut -c1-5
printf '1\n2\n' | sed -n '/2/p'
echo abc | grep -q b && echo yes
seq 3 | awk '{s=s $1} END{print s}'
printf 'x\ty\n' | cut -f2
echo A | tr 'A-Z' 'a-z'
printf 'ab\ncd\n' | wc -l
echo test | rev | rev
seq 4 | awk 'END{print NR}'
echo 'a.b' | sed 's/\./-/'
printf 'q\n' | tee /tmp/dt-tee > /dev/null && cat /tmp/dt-tee
printf '3\n1\n2\n' | sort -n | head -2
echo 'aaa' | sed 's/a/b/2'
printf 'x\n' | awk '{print length($0)}'
echo 'a b c' | awk '{print $2,$3}'
printf '10\n9\n' | sort -n | tail -1
echo 'test' | md5sum | cut -c1-4
printf '%s\n' one two | tac
echo 'A,B' | cut -d, -f2
printf 'q\nq\nq\n' | sort -u | wc -l
echo abc | sed 's/b//'
printf 'b\na\nc\n' | sort | head -2
echo 'x' | sed 's/x/[&]/'
printf '1 2 3\n' | awk '{print $1+$3}'
seq 3 | sed -n '1p;3p'
echo 'a-b-c' | tr '-' '\n' | tail -1
printf 'aa\nbb\n' | uniq -c | tr -s ' '
echo 'Hello' | cut -c2-3
printf 'z\n' | wc -c
echo 'k=v' | awk -F= '{print $2}'
printf 'abc\n' | sum
printf 'abc\n' | cksum
printf 'abc\n' | sha256sum | cut -c1-16
printf 'abc\n' | sha1sum | cut -c1-16
printf 'abc\n' | md5sum | cut -c1-16
printf 'abc\n' | base64
printf 'abc\n' | od -An -tx1
printf 'c\na\nb\n' | sort -r | tr '\n' ' '
seq 5 | awk '{t+=$1; if($1%2) o+=$1} END{print t,o}'
printf 'x1\ny2\n' | sed 's/[0-9]//'
echo 'a,b,c' | awk -F, '{print NF}'
printf 'z\nb\n' | sort -u | wc -l
seq 4 | tac | head -2
printf 'q\n' | sed 's/q/Q/;s/Q/!/'
echo 'A B' | tr -s ' ' '_'
seq 3 | awk 'NR%2'
find /tmp/dtfind -name '*.txt' | sort
find /tmp/dtfind -type d | sort
find /tmp/dtfind -type f | wc -l
find /tmp/dtfind -maxdepth 1 | sort
grep -v 1 /tmp/dtfind/a/x.txt; echo ok
grep -l 1 /tmp/dtfind/a/x.txt /tmp/dtfind/b/y.txt
find /tmp/dtfind -name 'y*'
printf 'aaa\n' | sed 's/a/b/g'
printf 'ab\ncd\n' | sed '1d'
printf 'ab\ncd\n' | sed '$d'
printf 'one two\n' | sed 's/\([a-z]*\) \([a-z]*\)/\2 \1/'
seq 5 | awk '{a[NR]=$1} END{for(i=NR;i>0;i--) printf "%s ", a[i]; print ""}'
printf 'x\n' | sed 's/x/y/;t;s/$/!/'
seq 3 | awk 'BEGIN{FS=""}{print NF}'
printf 'a.b.c\n' | sed 's/\./:/g'
echo 'test' | awk '{gsub(/e/,"E"); print}'
seq 4 | awk 'NR==2,NR==3'
f() { [ $1 -le 0 ] && echo done || { echo $1; f $(($1 - 1)); }; }; f 5
f() { echo "x$1"; [ $1 -lt 3 ] && f $(($1 + 1)); }; f 1
for i in 1 2 3; do for j in a b; do echo $i$j; done; done
i=0; while [ $i -lt 3 ]; do i=$((i+1)); done; echo $i
echo $(( (2 + 3) * 4 ))
x=abc; echo ${x}def ${x%c} ${x#a}
set -- a b c; echo $# $1 $3
set -- a b; echo "$@"
set -- "a b" c; echo $#
false; echo $?
true; echo $?
IFS=:; x=a:b; for i in $x; do echo $i; done
name=world; echo "hello $name"
echo "${undefined:-default}"
x=; echo "${x:-empty}"
( exit 3 ); echo $?
( echo sub ); echo main
{ echo a; echo b; } | wc -l
trap 'echo caught' EXIT; echo body
trap '' INT; echo ignored
x=$(exit 4); echo $?
false | true; echo $?
true | false; echo $?
echo start; ( exit 1 ) || echo failed
sh /tmp/dtbig
sh /tmp/dts
sh /tmp/dther
sh /tmp/dtf
sh /tmp/dtre
sh /tmp/dtj
sh /tmp/dt-rp.sh
printf 'a\nb\n' | sort -r
seq 6 | sed -n '2,4p'
echo 'x:y:z' | cut -d: -f2
printf '1\n2\n2\n3\n' | uniq -c
seq 5 | paste -sd,
echo 'Hello' | tr 'A-Z' 'a-z'
printf 'b\na\nc\n' | sort | head -2
seq 3 | while read n; do echo "n=$n"; done
echo '  trim  ' | sed 's/^ *//;s/ *$//'
printf 'x\ty\n' | cut -f2
printf 'abc' | od -An -tx1
echo 'test' | md5sum
seq 4 | xargs -n2 echo
echo '1.5 2.5' | awk '{printf "%.1f\n", $1+$2}'
expr 17 % 5
echo 'a b c' | cut -d' ' -f2-3
printf 'x\n' | sed 'p'
echo 'aXbXc' | tr 'X' '\n'
echo 'aaa' | awk '{gsub(/a/,"b"); print}'
printf '1\n10\n2\n' | sort -n
printf '1\n10\n2\n' | sort
seq 4 | tac
echo 'xy' | sed 's/x//'
sh /tmp/dtar
sh /tmp/dtu
sh /tmp/dtfs.sh
sh /tmp/dtpf
# Argument limits that were silently truncating: a long single argument, and many
# arguments. Both regressed once already, in opposite directions. The awk program below
# is 2018 characters, past the 1024 that used to cut it in half and make awk report a
# syntax error in a program it was never given whole.
awk 'BEGIN{s=0;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;s+=1;print s}'
echo $(seq 30)
set -- $(seq 25); echo $#
printf 'abc 123\nxy 789\nqq 456\n' | sed 's/a/X/g'
printf 'abc 123\nxy 789\nqq 456\n' | sed 's/[0-9]/N/g'
printf 'abc 123\nxy 789\nqq 456\n' | sed 's/^/>/'
printf 'abc 123\nxy 789\nqq 456\n' | sed 's/$/</'
printf 'abc 123\nxy 789\nqq 456\n' | sed 's/  */ /g'
printf 'abc 123\nxy 789\nqq 456\n' | sed 's/.*/\U&/'
printf 'abc 123\nxy 789\nqq 456\n' | sed 'y/abc/xyz/'
printf 'abc 123\nxy 789\nqq 456\n' | sed 's/\(.\)\(.\)/\2\1/'
printf 'abc 123\nxy 789\nqq 456\n' | awk '{print NR": "$0}'
printf 'abc 123\nxy 789\nqq 456\n' | awk '{s+=$2; print s}'
printf 'abc 123\nxy 789\nqq 456\n' | awk 'END{print NR}'
printf 'abc 123\nxy 789\nqq 456\n' | awk '/abc/{print}'
printf 'abc 123\nxy 789\nqq 456\n' | awk '{print toupper($1)}'
printf 'abc 123\nxy 789\nqq 456\n' | awk 'NF>1{print $2}'
printf 'abc 123\nxy 789\nqq 456\n' | awk '{print length($0)}'
printf 'abc 123\nxy 789\nqq 456\n' | awk 'BEGIN{print "x"}{print $1}'
seq 5 | md5sum
printf 'abc' | base64
seq 100 | sum
echo abc | od -An -tx1
printf 'a,b\nc,d\n' | cut -d, -f2
seq 10 | nl
printf 'x\ny\n' | paste -sd+
seq 4 | fold -w2
echo test | sha256sum
seq 500 | awk '{s+=$1} END{print s}'
awk 'BEGIN{for(i=1;i<=500;i++)t+=i; print t}'
sh /tmp/dtalgo.sh
sh /tmp/dtreal.sh
# /proc contents were untestable while qemu ran outside the root: it read the host's
# /proc and reported the host kernel version. With chroot both sides see the same files.
cat /proc/sys/kernel/hostname
cat /proc/sys/kernel/osrelease
head -1 /proc/stat | cut -d' ' -f1
cat /proc/loadavg | cut -d' ' -f1-3
grep -c . /proc/meminfo
# Paths, the working directory and symlink resolution were all untestable while qemu ran
# outside the root: it read the host's /etc, started in the host's directory and followed
# absolute links to host binaries. Under chroot they are ordinary cases.
cat /etc/hostname
pwd
cd /tmp && pwd
echo $PWD
command -v ls
readlink /usr/bin/basename
stat -c %s /etc/hostname
# Absolute paths into the real guest filesystem. These were unreachable while qemu ran
# outside the root - it read the host's /etc/passwd, and the counts never agreed.
head -1 /etc/passwd | cut -d: -f1
cut -d: -f1 /etc/passwd | head -3
find /etc -maxdepth 1 -type f | wc -l
test -r /etc/passwd && echo readable
wc -l /etc/passwd | awk '{print ($1 > 0)}'
# File metadata: mode, owner, type and permission tests over a real guest file.
stat -c %a /etc/passwd
stat -c %U /etc/passwd
stat -c %F /etc/passwd
ls -l /etc/passwd | cut -d' ' -f1
find /etc -perm -644 | wc -l
printf 'a\nb\nc\n' | sed -n '$p'
seq 5 | awk 'NR==3{print}'
echo abc | cut -c2-3
seq 3 | awk '{sum+=$1}END{print sum}'
# base32 was here and tested nothing: neither the guest root nor the static busybox has the applet,
# so both sides answered "applet not found" and the comparison counted that as agreement. Removed
# rather than left as a case that cannot fail. base64 covers the same code path and does exist.
# 64-bit integer bit operations, which is where the bitfield instructions surface in a real program:
# shifts, masks, rotations and a negative operand through Python's own arithmetic.
# One line, because this file is split by line: a multi-line command became six fragments that each
# failed to parse on both sides and were counted as six agreements.
python3 -c 'x=0xDEADBEEFCAFEBABE; print(hex(x & 0xFFFFFFFF), hex(x | 0x11111111), hex(x ^ 0xFFFF), hex(x << 12 & 0xFFFFFFFFFFFFFFFF), hex(x >> 16)); print(hex(((x << 20) | (x >> 44)) & 0xFFFFFFFFFFFFFFFF), 0 > 1); y=-1234567; print(y >> 3, y & 0xFFFF, x.bit_length(), y.bit_length())' 2>&1

echo test | busybox base64
# Root filesystem paths a program may probe. Under chroot both sides see the same ones.
cat /etc/hosts | head -1
cat /etc/group | head -1 | cut -d: -f1
ls /root | head -1
test -d /var/tmp && echo exists
printf 'a\n\nb\n' | grep -c '^$'
seq 5 | sed '2d'
printf 'abc' | rev
echo 'a  b' | tr -s ' '
seq 3 | awk '{printf "%s,", $1}'
printf 'x\n' | cat -n
seq 4 | tac
seq 20 | awk 'NR%4==0' | wc -l
printf 'a1b2\n' | tr -d '0-9'
echo abc | sed 's/b/[&]/'
printf '1\n2\n3\n' | awk '{a[NR]=$1} END{for(i=NR;i>0;i--) print a[i]}'
# Edge cases: empty input, a lone newline, a single character, and the escapes that
# separate a literal from a metacharacter.
printf '' | wc -l | awk '{print $1}'
printf '\n' | wc -l
printf 'a' | od -An -c
printf '\t\n' | cat -A
echo 'a.b' | grep -c 'a\\.b'
echo 'a*b' | grep -c 'a[*]b'
echo 'axb' | grep -c 'a\\.b'
# Interval bounds, anchors and character classes - including the cases that must NOT
# match. A loose engine passes the positive cases and fails these.
echo aaa | grep -c 'a\\{2,3\\}'
echo aa | grep -c 'a\\{3\\}'
echo abc | grep -c '^b' || true
echo abc | grep -c 'b$'
printf 'a\nb\n' | grep -vc 'a'
echo ABC | grep -ic 'abc'
echo 'a1' | grep -c '[[:alpha:]][[:digit:]]'
echo '1a' | grep -c '[[:alpha:]][[:digit:]]' || true
echo 'a b c' | awk '{print NF}'
echo 'a b c' | awk '{print $NF}'
printf '1 2\n3 4\n' | awk '{print $1+$2}'
echo x | sed 's/x/y/;s/y/z/'
seq 3 | sed -n '2,3p'
echo abc | sed 'y/abc/xyz/'
printf 'a\nb\nc\n' | sed -n '/b/p'
echo 5 | awk '{print ($1>3)?"big":"small"}'
# Control flow a script actually uses: recursion through command substitution, case
# branches accumulating state, and set -e with a trap and a recovered failure.
fact() { if [ "$1" -le 1 ]; then echo 1; else echo $(( $1 * $(fact $(( $1 - 1 ))) )); fi; }; echo "5! = $(fact 5)"
out=""; for i in 1 2 3; do case $i in 1) out="$out one" ;; 2) out="$out two" ;; *) out="$out many" ;; esac; done; echo "$out"
fib() { if [ "$1" -lt 2 ]; then echo "$1"; else echo $(( $(fib $(( $1-1 ))) + $(fib $(( $1-2 ))) )); fi; }; echo "fib(7) = $(fib 7)"
false || echo recovered
printf 'a b\nc d\n' | awk '{print $2}'
printf 'x\ny\n' | sed '1!G;h;$!d'
seq 5 | awk 'BEGIN{s=0}{s+=$1}END{printf "%.2f\n", s/5}'
printf 'AbC\n' | tr '[:upper:]' '[:lower:]'
echo 'a b' | cut -d' ' -f1
printf 'a\nb\nc\n' | sed -n '1~2p'
seq 10 | awk 'NR==1,NR==3' | wc -l
printf 'x y z\n' | awk '{OFS="-"; $1=$1; print}'
echo 10 | awk '{print $1/4}'
printf 'aa\nbb\n' | uniq -c
seq 5 | sort -n | head -2 | tail -1
printf 'a\nb\n' | sed '$!d'
seq 3 | awk '{$0="x" $0}1'
echo 'A,B' | tr ',' '\n' | sort
printf '1\n2\n' | awk 'END{print NR}'
echo abc | grep -o 'b'
seq 4 | xargs -I{} echo 'v{}'
printf 'a b\nc d\n' | awk '{print $1}' FS=' '
seq 5 | sed -e 's/^/x/' -e 's/$/y/'
echo 'k=v' | cut -d= -f2
printf 'A\nB\n' | tr 'AB' 'XY'
seq 3 | awk '{s=s $0} END{print length(s)}'
printf 'one two\n' | awk '{print toupper($2)}'
# Two scripts that do a job rather than exercise a feature: a mini build that scans a
# source list and reports, and a report that averages a column and finds the top scorer.
srcs=$(printf 'main.c\nutil.c\nmain.h\n'); c_files=$(printf '%s\n' "$srcs" | grep '\.c$' | sort); count=$(printf '%s\n' "$c_files" | wc -l); echo "$count"; printf '%s\n' "$c_files" | while read -r f; do echo "  ${f%.c}.o"; done
printf 'alice:90\nbob:75\ncarol:88\ndave:60\n' | awk -F: '{t+=$2;n++;if($2>=80)p++} END{printf "n=%d total=%d avg=%.1f pass=%d\n",n,t,t/n,p}'
printf 'alice:90\nbob:75\ncarol:88\ndave:60\n' | sort -t: -k2 -n | tail -1 | cut -d: -f1
# Holding more descriptors than the old table allowed. Three places capped at 64 - the
# descriptor table, the lowest-free search and F_DUPFD - and only the third showed up.
i=1; while [ $i -le 70 ]; do eval "exec $((i+2))>/tmp/dtf_$i"; i=$((i+1)); done; echo held; i=1; while [ $i -le 70 ]; do eval "exec $((i+2))>&-"; i=$((i+1)); done; echo released
# Twenty concurrent subshells. The process table held 16, and NPROC claimed 100, so fork
# failed with an out-of-memory message that had nothing to do with memory. Sorted to take
# scheduling order out of it.
sh -c 'i=0; while [ $i -lt 20 ]; do (echo p$i) & i=$((i+1)); done; wait' | sort | wc -l
# Signal delivery. rt_sigaction used to record nothing and kill used to raise nothing, so
# `trap ... ; kill -INT $$` printed neither the trap nor an error - the interface answered
# and the implementation was a constant.
sh -c "trap 'echo caught' INT; kill -INT \$\$; echo after"
sh -c "trap 'echo u' USR1; kill -USR1 \$\$; echo done"
kill -0 $$ && echo alive
sh -c "trap 'echo a' EXIT; exit 3"
# trap - TERM resets to the default action; the exit status must be 128 + 15, not a constant.
sh -c "trap - TERM; kill -TERM \$\$" ; echo "rc=$?"
sh -c "trap 'echo one' USR1; trap 'echo two' USR2; kill -USR1 \$\$; kill -USR2 \$\$; echo end"
printf 'a\nb\nc\n' | sed -n '$!p'
seq 5 | awk '{printf "%03d\n", $1}'
echo a b c | tr ' ' '\n' | sort | uniq
seq 3 | sed 's/1/one/;s/3/three/'
printf 'A:B\n' | cut -d: -f2 | tr 'A-Z' 'a-z'
printf 'a\tb\n' | awk -F'\t' '{print $2}'
seq 4 | sed 'N;s/\n/+/'
# sed: the hold space across two lines, and a range that ends on the same line
printf 'a\nb\nc\n' | sed -n '1h;2{x;p};3p'
printf 'a\nb\nc\nd\n' | sed -n '/b/,/c/!p'
# awk: string to number coercion and an empty field
printf 'x 1\ny\n' | awk '{n=$2+0; print $1, n, NF}'
# sh: arithmetic on unset variables and the ${x:-default} forms
sh -c 'unset x; echo $((x+1)) ${x:-d} ${x-d}'
# sed: a substitution whose replacement contains the delimiter
echo 'a/b' | sed 's|/|\\|'
# awk: printf with a width from a variable
printf '1 5\n' | awk '{printf "%*d\n", $2, $1}'
# awk: modifying a field rebuilds $0 and NF
printf 'a b c\n' | awk '{$2="X"; print; print NF}'
# awk: END runs with the last record still in $0
printf '1\n2\n3\n' | awk 'END{print NR, $0}'
# sed: a substitution with & and \& in the replacement
echo 'abc' | sed 's/b/[&]/; s/a/\\&/'
# sed: y/// transliteration versus tr
# sed: an address range with a regex on both ends
printf 'a\nb\nc\nd\n' | sed -n '/b/,/c/p'
# awk: substr with a negative length and a start past the end
echo abcdef | awk '{print substr($0,2,0) "|" substr($0,99,3) "|" substr($0,0,2)}'
# awk: printf rounding at a .5 boundary
awk 'BEGIN{printf "%.0f %.0f %.1f\n", 0.5, 1.5, 2.25}'
# sh: a case pattern with several alternatives and a glob
sh -c 'for v in abc abd xbc; do case $v in a*c|x?c) echo "hit $v";; *) echo "miss $v";; esac; done'
# sed: the N command reaching end of file without a following line
printf 'one\n' | sed 'N;s/\n/+/'
# awk: assigning to NF truncates the record
printf 'a b c d\n' | awk '{NF=2; print; print NF}'
# awk: uninitialised variables compare equal to zero and the empty string
awk 'BEGIN{if (u == 0 && u == "") print "unset-is-zero-and-empty"}'
# awk: changing FS mid-stream only affects the next record
printf 'a:b\nc:d\n' | awk 'NR==1{FS=":"} {print $1}'
# sed: the b command jumping to a label, and t only on a successful substitution
printf 'x\ny\n' | sed ':a;s/^x$/X/;ta'
# sh: ${#var} and ${var%%pattern} / ${var##pattern}
sh -c 'v=a/b/c; echo ${#v} ${v%%/*} ${v##*/}'
# printf: negative and zero-padded widths
printf '[%05d][%-5d][%+d]\n' 42 42 42
# awk: sprintf and string repetition through a loop
awk 'BEGIN{s=""; for(i=0;i<3;i++) s = s "ab"; printf "%s|%s\n", s, sprintf("%03d", 7)}'
# ld1/st1 post-index: a block copy, the shape CPython's fast paths take
printf 'abcdefghijklmnopqrstuvwx' | od -An -c | head -2
# sh: a copy loop that advances a pointer past 16 bytes at a time
head -c 40 /dev/zero | tr '\0' 'x' | wc -c
# awk: a BEGIN block that never reads input, and printf with escaped percent
awk 'BEGIN{printf "%d%% of %s\n", 50, "eighty"}'
# awk: changing OFS and reassigning a field rebuilds $0 with the new separator
printf 'a b c\n' | awk 'BEGIN{OFS="-"}{$1=$1; print}'
# sed: N joining pairs of lines, and $ matching the last line after a join
printf '1\n2\n3\n4\n' | sed 'N;s/\n/+/'
# sh: a case statement with a glob pattern and a fallthrough default
sh -c 'for f in a.txt b.log c.txt; do case $f in *.txt) echo "text:$f";; *) echo "other:$f";; esac; done'
# sh: set -e must stop at the first failure, and $? reports it
sh -c 'set -e; false; echo unreachable' ; echo "status=$?"
# printf: field width from an argument, and a literal backslash
printf '%*d|\\n' 6 42
# awk: substr with a start past the end, and length of an empty field
printf 'abc\n' | awk '{print substr($0, 9) length("") "|" index($0, "z")}'
echo 'hello' | sed 'y/el/ip/'
# printf: escaped percent and field width reuse
printf '%s|%5.2f|%%\n' ab 3.14159
# awk: getline from a pipe inside a loop
printf 'x\n' | awk '{ "echo A; echo B" | getline v; print v }'
echo 'x' | tr 'a-z' 'n-za-m'
printf '1\n2\n3\n' | awk 'NR>1{print prev}{prev=$0}'
# A signal death is not covered here. `kill $$` inside the command kills whichever shell the
# runner put around it, and the two runners enclose it differently, so the case measured the
# harness rather than the implementation. It is covered by the unit suite instead, where the wait
# status can be constructed directly and compared with the encoding a shell expects.

# sh: a child that exits 3, so the plain exit path is covered beside the signal one
sh -c 'sh -c "exit 3"; echo "status=$?"'
sh /tmp/dtreal2.sh
sh /tmp/dtstress.sh
sh /tmp/dtlnk.sh
sh /tmp/dtex
EOF
# The same guard the sweeps have: an emptied case list would report "0 same, 0 different",
# which reads like a clean run.
if [ $((pass + fail)) -lt 100 ]; then
    echo "diff test: only $((pass + fail)) case(s) ran, expected at least 100" >&2
    exit 1
fi
if [ "$known" -gt 0 ]; then
    echo "diff test: $pass same, $fail different, $known known-different"
else
    echo "diff test: $pass same, $fail different"
fi
if [ -n "$empty" ]; then
    echo "  $(( $(printf '%s' "$empty" | grep -c '^  \[') )) case(s) produced no output on either side:"
    printf '%s\n' "$empty"
fi
[ "$fail" -eq 0 ]
