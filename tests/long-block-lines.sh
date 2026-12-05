#!/bin/sh
# Regression test: block output longer than BUFSIZ (8 KiB) or than a pipe
# (64 KiB) must reach the bar whole, without hiding the block, its later lines
# or its neighbours, and without stopping it from running again. A persistent
# block shows complete lines only. A command writing endlessly is cut off with
# an error instead of growing the bar's memory; once it is stopped, its block
# shows the complete lines read before. Needs no X server.
#
# The bar runs in the background until what is checked has happened, with
# wide deadlines for slow runners, rather than for a fixed time under
# timeout(1): uutils timeout 0.2.2 (Ubuntu 25.10) exits with 125 without
# waiting for the command when -k is given.

I3XROCKS=${I3XROCKS:-./i3xrocks}

tmp=$(mktemp -d)
bar=

cleanup() {
	[ -z "$bar" ] || kill -KILL "$bar" 2>/dev/null
	[ -s "$tmp/endless.pid" ] && kill -KILL "$(cat "$tmp/endless.pid")" 2>/dev/null
	rm -rf "$tmp"
}
trap cleanup EXIT

fail() {
	echo "FAIL: $*"
	exit 1
}

# Retry the command for up to $1 tenths of a second until it succeeds
wait_for() {
	n=$1
	shift
	until "$@"; do
		[ "$n" -gt 0 ] || return 1
		n=$((n - 1))
		sleep 0.1
	done
}

# The bar is running, not exited and waiting to be reaped
running() {
	kill -0 "$bar" 2>/dev/null &&
		! grep -q '^State:[[:space:]]*Z' "/proc/$bar/status" 2>/dev/null
}

stopped() {
	! running
}

# Print $2 copies of the character $1
repeat() {
	head -c "$2" /dev/zero | tr '\0' "$1"
}

cat >"$tmp/long.sh" <<'EOF'
head -c 9000 /dev/zero | tr '\0' A
echo
EOF

cat >"$tmp/lines.sh" <<'EOF'
head -c 9000 /dev/zero | tr '\0' B
printf '\nshort\n#00FF00\n'
EOF

cat >"$tmp/huge.sh" <<'EOF'
head -c 1572864 /dev/zero | tr '\0' C
echo
EOF

cat >"$tmp/json.sh" <<'EOF'
awk 'BEGIN { printf "{\"full_text\":\""; for (i = 0; i < 9000; i++) printf "\\\""; print "\"}" }'
EOF

cat >"$tmp/stream.sh" <<'EOF'
echo first
printf 'part-one-'
sleep 1
echo part-two
EOF

cat >"$tmp/counter.sh" <<'EOF'
n=$(($(cat "$1" 2>/dev/null || echo 0) + 1))
echo "$n" >"$1"
printf '%s:' "$n"
head -c 102400 /dev/zero | tr '\0' D
echo
EOF

# A first line, then bytes without end and without a newline, until the test
# stops it (its PID is written to $1)
cat >"$tmp/endless.sh" <<'EOF'
echo $$ >"$1"
echo first
exec tr '\0' E </dev/zero
EOF

cat >"$tmp/conf" <<EOF
[left]
command=echo left
interval=once

[long]
command=sh $tmp/long.sh
interval=once

[lines]
command=sh $tmp/lines.sh
interval=once

[huge]
command=sh $tmp/huge.sh
interval=once

[json]
command=sh $tmp/json.sh
format=json
interval=once

[stream]
command=sh $tmp/stream.sh
interval=persist

[big]
command=sh $tmp/counter.sh $tmp/counter
interval=1

[endless]
command=sh $tmp/endless.sh $tmp/endless.pid
interval=once

[right]
command=echo right
interval=once
EOF

last_line() {
	grep '^,\[' "$tmp/out" | tail -n 1 >"$tmp/last"
}

# Number of distinct runs of the 100 KiB block shown in full
runs() {
	grep -o '"full_text":"[0-9]*:D*"' "$tmp/out" | sort -u |
		awk '{ s = $0; sub(/^"full_text":"[0-9]*:/, "", s); sub(/"$/, "", s);
		       if (length(s) == 102400) n++ } END { print n + 0 }'
}

limit_reported() {
	grep -qF "wrote over 16 MiB without a status" "$tmp/err" || stopped
}

settled() {
	last_line
	grep -qF '"name":"endless","full_text":"first"' "$tmp/last" &&
		grep -qF '"full_text":"part-one-part-two"' "$tmp/last" &&
		[ "$(runs)" -ge 2 ] || stopped
}

"$I3XROCKS" -c "$tmp/conf" </dev/null >"$tmp/out" 2>"$tmp/err" &
bar=$!

# Once the bar stops reading the endless output, stop its command, then give
# the blocks time to show. On failure, the checks below tell what is missing.
if wait_for 300 limit_reported && running; then
	kill "$(cat "$tmp/endless.pid")"
	wait_for 300 settled
fi

if stopped; then
	wait "$bar"
	rc=$?
	bar=
	sort -u "$tmp/err" | head -c 2000
	fail "i3xrocks exited with $rc"
fi

# Stop the bar; it waits for its commands, so force it if one is stuck
kill -TERM "$bar"
wait_for 30 stopped || kill -KILL "$bar"
wait "$bar"
bar=
sort -u "$tmp/err" | head -c 2000

last_line
[ -s "$tmp/last" ] || fail "no status line printed"

names=$(grep -o '"name":"[a-z]*"' "$tmp/last" | tr -d '\n')
[ "$names" = '"name":"left""name":"long""name":"lines""name":"huge""name":"json""name":"stream""name":"big""name":"endless""name":"right"' ] ||
	fail "blocks missing or out of order: $names"

has() {
	printf '%s' "$1" >"$tmp/pattern"
	grep -qF -f "$tmp/pattern" "$2"
}

has "\"full_text\":\"$(repeat A 9000)\"" "$tmp/last" ||
	fail "9000-byte line not shown"
has "\"full_text\":\"$(repeat B 9000)\",\"short_text\":\"short\",\"color\":\"#00FF00\"" "$tmp/last" ||
	fail "lines after a 9000-byte line lost"
has "\"full_text\":\"$(repeat C 1572864)\"" "$tmp/last" ||
	fail "1.5 MiB line not shown"
has "\"full_text\":\"$(awk 'BEGIN { for (i = 0; i < 9000; i++) printf "\\\"" }')\"" "$tmp/last" ||
	fail "9000 escaped quotes from a JSON block not shown"

grep -qF '"name":"stream","full_text":"first"' "$tmp/out" ||
	fail "first persistent line not shown"
grep -qF '"full_text":"part-one-"' "$tmp/out" &&
	fail "partial persistent line shown"
grep -qF '"full_text":"part-one-part-two"' "$tmp/last" ||
	fail "persistent line written in two parts not shown"

# The 100 KiB block runs every second and shows each run in full
runs=$(runs)
[ "$runs" -ge 2 ] || fail "100 KiB block shown $runs times, expected at least 2"

# Errors reach the bar only with -v; the log always has them
grep -qF "[endless] Command 'sh $tmp/endless.sh $tmp/endless.pid' wrote over 16 MiB without a status" "$tmp/err" ||
	fail "endless output not reported"
grep -qF '"name":"endless","full_text":"first"' "$tmp/last" ||
	fail "line written before endless output not shown once the command stopped"

echo "PASS"
