#!/bin/sh
# Malformed block values must keep the status stream and click messages
# readable. Run without X and check the bytes sent over both interfaces.

I3XROCKS=${I3XROCKS:-./i3xrocks}
export LC_ALL=C
unset DISPLAY

tmp=$(mktemp -d) || exit 1
bar=
failed=0

# Retry for up to $1 tenths of a second, as in long-block-lines.sh.
wait_for() {
	n=$1
	shift
	until "$@"; do
		[ "$n" -gt 0 ] || return 1
		n=$((n - 1))
		sleep 0.1
	done
}

stopped() {
	! kill -0 "$bar" 2>/dev/null ||
		grep -q '^State:[[:space:]]*Z' "/proc/$bar/status" 2>/dev/null
}

stop_bar() {
	[ -n "$bar" ] || return 0
	kill -TERM "$bar" 2>/dev/null
	wait_for 30 stopped || kill -KILL "$bar" 2>/dev/null
	wait "$bar" 2>/dev/null
	bar=
}

cleanup() {
	stop_bar
	rm -rf "$tmp"
}
trap cleanup EXIT

fail() {
	echo "FAIL: $*"
	failed=1
}

start_bar() {
	"$I3XROCKS" -c "$tmp/conf" <"$1" >"$tmp/out" 2>"$tmp/err" 3<&- 4<&- 5<&- &
	bar=$!
}

last_row() {
	grep '^,\[' "$tmp/out" 2>/dev/null | tail -n 1
}

has() {
	grep -qF -- "$1" "$2"
}

valid_utf8() {
	iconv -f UTF-8 -t UTF-8 <"$1" >/dev/null 2>&1
}

replacement=$(printf '\357\277\275')
emoji=$(printf '\360\237\230\200')
# Latin-1 byte, encoded surrogate, truncated sequence, overlong encoding,
# and valid UTF-8 neighbours. ASCII separators bound the malformed sequences.
raw=$(printf 'caf\351/\355\240\200/\360\237\230/\300\257/\303\251\360\237\230\200')
repaired=$(printf 'caf%s/%s%s%s/%s/%s%s/\303\251%s' \
	"$replacement" "$replacement" "$replacement" "$replacement" \
	"$replacement" "$replacement" "$replacement" "$emoji")

cat >"$tmp/bytes.sh" <<'EOF'
printf 'caf\351/\355\240\200/\360\237\230/\300\257/\303\251\360\237\230\200\n'
EOF

cat >"$tmp/json-bytes.sh" <<'EOF'
printf '{"full_text":"caf\351/\355\240\200/\360\237\230/\300\257/\303\251\360\237\230\200"}\n'
EOF

cat >"$tmp/conf" <<EOF
[plain]
command=sh $tmp/bytes.sh
interval=once
[config]
full_text=$raw
[label]
label=$raw
command=printf '%s\n' :end
interval=once
[quoted]
full_text="$raw"
[json]
command=sh $tmp/json-bytes.sh
format=json
interval=once
[compound]
full_text=compound
separator=["$(printf 'caf\351')"]
[surrogates]
command=printf '%s\n' '{"full_text":"\ud83d\ude00","short_text":"\ud800","color":"\udc00","background":"\ud800x"}'
format=json
interval=once
[fraction]
command=printf '%s\n' '{"full_text":"fraction","min_width":1.5}'
format=json
interval=once
EOF

# Give the invalid and valid raw values distinct block names.
cat >>"$tmp/conf" <<'EOF'
[plus]
full_text=raw
min_width=+10
[leading-zero]
full_text=raw
min_width=015
[trailing-dot]
full_text=raw
min_width=1.
[minus]
full_text=raw
min_width=-
[bad-array]
full_text=raw
separator=[1,,2]
[bad-object]
full_text=raw
separator={"a":}
[open-array]
full_text=raw
separator=[1,2
[integer]
full_text=raw
min_width=10
[exponent]
full_text=raw
min_width=-1.5e3
[boolean]
full_text=raw
separator=true
[null]
full_text=raw
separator=null
[valid-array]
full_text=raw
separator=[1,{"a":"b"}]
EOF

status_ready() {
	last_row >"$tmp/last"
	for name in plain label json surrogates fraction; do
		has "\"name\":\"$name\"" "$tmp/last" || return 1
	done
}

# These inputs contain no adjacent object literals inside a value. Split
# the status row at the block boundaries so each assertion names its block.
select_block() {
	grep -F "\"name\":\"$1\"" "$tmp/blocks" >"$tmp/block"
}

expect_block() {
	select_block "$2" && has "$3" "$tmp/block" || fail "$1 ($2): expected $3"
}

start_bar /dev/null
if wait_for 300 status_ready; then
	stop_bar
	awk -F '[}],[{]' '{
		for (i = 1; i <= NF; i++)
			print (i > 1 ? "{" : "") $i (i < NF ? "}" : "")
	}' "$tmp/last" >"$tmp/blocks"

	for name in plain config label quoted json; do
		expected=$repaired
		[ "$name" != label ] || expected=$repaired:end
		expect_block "1 UTF-8 repair" "$name" "\"full_text\":\"$expected\""
		valid_utf8 "$tmp/block" || fail "1 UTF-8 repair ($name): invalid bytes on the status line"
	done

	expect_block "2 raw values" plus '"min_width":"+10"'
	expect_block "2 raw values" leading-zero '"min_width":"015"'
	expect_block "2 raw values" trailing-dot '"min_width":"1."'
	expect_block "2 raw values" minus '"min_width":"-"'
	expect_block "2 raw values" bad-array '"separator":"[1,,2]"'
	expect_block "2 raw values" bad-object '"separator":"{\"a\":}"'
	expect_block "2 raw values" open-array '"separator":"[1,2"'
	expect_block "2 raw values" integer '"min_width":10}'
	expect_block "2 raw values" exponent '"min_width":-1.5e3}'
	expect_block "2 raw values" boolean '"separator":true}'
	expect_block "2 raw values" null '"separator":null}'
	expect_block "2 raw values" valid-array '"separator":[1,{"a":"b"}]}'

	expect_block "3 compound UTF-8 repair" compound "\"separator\":\"[\\\"caf$replacement\\\"]\""
	valid_utf8 "$tmp/block" || fail "3 compound UTF-8 repair: invalid bytes on the status line"

	expect_block "4 surrogate escapes" surrogates "\"full_text\":\"$emoji\""
	expect_block "4 surrogate escapes" surrogates "\"short_text\":\"$replacement\""
	expect_block "4 surrogate escapes" surrogates "\"color\":\"$replacement\""
	expect_block "4 surrogate escapes" surrogates "\"background\":\"${replacement}x\""
	valid_utf8 "$tmp/block" || fail "4 surrogate escapes: invalid bytes on the status line"

	expect_block "7 JSON fraction" fraction '"min_width":1.5}'
else
	cat "$tmp/err"
	fail "1-4 and 7: status rows for the byte, raw value, surrogate and fraction cases did not arrive"
	stop_bar
fi

# Keep the click pipe open until the block captures one complete line.
cat >"$tmp/click.sh" <<'EOF'
printf '{"full_text":"x","k\\"ey":"v\351","n":+10,"_a":[1,,2]}\n'
IFS= read -r line && printf '%s\n' "$line" >"$1.tmp" && mv "$1.tmp" "$1"
EOF
cat >"$tmp/conf" <<EOF
[click]
command=sh $tmp/click.sh $tmp/click.out
format=json
interval=persist
EOF

mkfifo "$tmp/click.in" || { fail "5 click: could not create the input pipe"; exit 1; }
exec 3<>"$tmp/click.in"
start_bar "$tmp/click.in"
if wait_for 300 has '"name":"click","full_text":"x"' "$tmp/out"; then
	printf '%s\n' '[' '{"name":"click","button":1}' >&3
	if wait_for 300 test -s "$tmp/click.out"; then
		valid_utf8 "$tmp/click.out" || fail "5 click: invalid UTF-8 in the message"
		has "\"k\\\"ey\":\"v$replacement\"" "$tmp/click.out" ||
			fail "5 click: escaped key or repaired value missing"
		has '"n":"+10"' "$tmp/click.out" || fail "5 click: +10 was not quoted"
		has '"_a":"[1,,2]"' "$tmp/click.out" || fail "5 click: malformed array was not quoted"
		has '"button":1,' "$tmp/click.out" || has '"button":1}' "$tmp/click.out" ||
			fail "5 click: expected button as the number 1"
	else
		fail "5 click: no message received by the block"
	fi
else
	fail "5 click: persistent block did not start"
fi
stop_bar
exec 3>&-

# Feed one update at a time and wait for it to be displayed before sending
# the next. This keeps adjacent lines from being coalesced by the reader.
cat >"$tmp/updates.sh" <<'EOF'
printf '%s\n' "$2"
exec cat "$1"
EOF
cat >"$tmp/conf" <<EOF
[recovery]
command=sh $tmp/updates.sh $tmp/recovery.in ready
interval=persist
[later]
command=sh $tmp/updates.sh $tmp/later.in later-0
interval=persist
EOF

seen_row() {
	last_row >"$tmp/last"
	has "$1" "$tmp/last" && has "$2" "$tmp/last"
}

recovery_updates() {
	wait_for 300 seen_row '"full_text":"ready"' '"full_text":"later-0"' || return 1
	printf 'bad-1\351\n' >&4
	wait_for 300 seen_row '"full_text":"bad-1' '"full_text":"later-0"' || return 1
	printf 'later-1\n' >&5
	wait_for 300 seen_row '"full_text":"bad-1' '"full_text":"later-1"' || return 1
	printf 'good-1\n' >&4
	wait_for 300 seen_row '"full_text":"good-1"' '"full_text":"later-1"' || return 1
	printf 'bad-2\351\n' >&4
	wait_for 300 seen_row '"full_text":"bad-2' '"full_text":"later-1"' || return 1
	printf 'later-2\n' >&5
	wait_for 300 seen_row '"full_text":"bad-2' '"full_text":"later-2"' || return 1
	printf 'good-2\n' >&4
	wait_for 300 seen_row '"full_text":"good-2"' '"full_text":"later-2"'
}

mkfifo "$tmp/recovery.in" "$tmp/later.in" ||
	{ fail "6 recovery: could not create the update pipes"; exit 1; }
exec 4<>"$tmp/recovery.in" 5<>"$tmp/later.in"
start_bar /dev/null
recovery_updates || fail "6 recovery: a bad, good or neighbouring update did not arrive"
stop_bar
exec 4>&- 5>&-
awk '/^,\[/ && /"full_text":"bad-1/ { started = 1 }
     started && /^,\[/ { print }' "$tmp/out" >"$tmp/rows"
valid_utf8 "$tmp/rows" || fail "6 recovery: a malformed update still breaks the stream"
for turn in 1 2; do
	grep -F "\"full_text\":\"bad-$turn$replacement\"" "$tmp/rows" |
		grep -qF "\"name\":\"later\",\"full_text\":\"later-$turn\"" ||
		fail "6 recovery: later-$turn missing beside the repaired bad-$turn"
done
awk 'index($0, "\"name\":\"later\"") == 0 || $0 !~ /\]$/ { exit 1 }
     END { if (NR == 0) exit 1 }' "$tmp/rows" ||
	fail "6 recovery: incomplete status row or missing neighbouring block"

[ "$failed" -eq 0 ] || exit 1
echo "PASS: all seven invalid block output cases"
