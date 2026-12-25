#!/bin/sh
# Test of packaging/bin/statusbar-gps-ntp against a scratch chrony directory
# and a stand-in chronyc that records its calls. No chrony, network or root
# needed, and nothing waits. Usage: gps_ntp_test.sh <avb source dir>
set -eu

SRC="${1:?usage: $0 <avb source dir>}"
TOOL="$SRC/packaging/bin/statusbar-gps-ntp"
T=$(mktemp -d "${TMPDIR:-/tmp}/gps-ntp.XXXXXX")
trap 'rm -rf "$T"' EXIT

fail() {
    echo "FAIL: $*" >&2
    exit 1
}
expect_eq() {  # expect_eq <what> <expected> <actual>
    [ "$2" = "$3" ] || fail "$1: expected [$2], got [$3]"
}
refused() {  # refused <what> <words the message has> <arguments...>
    what="$1"
    words="$2"
    shift 2
    if "$TOOL" "$@" > "$T/out" 2> "$T/err"; then
        fail "$what: was not refused"
    fi
    grep -q -- "$words" "$T/err" || fail "$what: the message lacks [$words]: $(cat "$T/err")"
}

SERVER=gps-ntp.example
LINE="server $SERVER iburst prefer minpoll -4 maxpoll -4 filter 64"

# The stand-in chronyc: every call is logged. `tracking` succeeds only while
# the file "running" is there; `sources` prints the file "sources".
cat > "$T/chronyc" << EOF
#!/bin/sh
echo "\$*" >> "$T/chronyc.log"
case "\$*" in
    "-n tracking") [ -e "$T/running" ] ;;
    "-n sources") cat "$T/sources" 2> /dev/null || true ;;
esac
EOF
chmod +x "$T/chronyc"
calls() { grep -v -e '^-n tracking$' -e '^-n sources$' "$T/chronyc.log" 2> /dev/null | tr '\n' ';'; rm -f "$T/chronyc.log"; }
chrony_runs() { : > "$T/running"; }
chrony_is_down() { rm -f "$T/running"; }
follows() { printf 'MS Name/IP address Stratum\n=====\n%s %s 1 -4 377\n^- pool.example 2 10 377\n' "$1" "$SERVER" > "$T/sources"; }
follows_nothing_of_ours() { printf 'MS Name/IP address Stratum\n=====\n^* pool.example 2 10 377\n' > "$T/sources"; }

export STATUSBAR_CHRONY_DIR="$T/chrony"
export CHRONYC="$T/chronyc"
export STATUSBAR_GPS_NTP_WAIT=0
OURS="$T/chrony/sources.d/statusbar-gps.sources"

# No chrony directory, and a chrony.conf that reads no sources directory.
chrony_is_down
refused "no chrony" "is chrony installed" set "$SERVER"
mkdir -p "$T/chrony"
printf 'pool pool.example iburst\n' > "$T/chrony/chrony.conf"
refused "no sourcedir" "sourcedir" set "$SERVER"
[ ! -e "$OURS" ] || fail "a refused set wrote the file"
printf 'pool pool.example iburst\nsourcedir %s/chrony/sources.d\n' "$T" > "$T/chrony/chrony.conf"

# What is no server name is refused before anything is written.
for bad in '' '-4' 'a b' 'a;b' 'a$(b)' 'a/b'; do
    refused "server [$bad]" "not a host name" set "$bad"
done
refused "two servers" "one server" set "$SERVER" other.example
refused "no command of that name" "unknown command" start
[ ! -e "$OURS" ] || fail "a refused set wrote the file"

# Where chrony is not running the file is written and chrony is told nothing.
"$TOOL" set "$SERVER" > "$T/out"
expect_eq "the line written" "$LINE" "$(cat "$OURS")"
expect_eq "calls with chrony down" "" "$(calls)"
grep -q "not running" "$T/out" || fail "set does not say chrony is not running"

# A server the running chrony does not follow yet: its sources are reloaded,
# and nothing is set offline.
chrony_runs
follows_nothing_of_ours
"$TOOL" set "$SERVER" > "$T/out" 2> "$T/err"
expect_eq "calls for a new server" "reload sources;" "$(calls)"
grep -q "has not selected" "$T/err" || fail "an unselected server is not reported"

# A server the running chrony follows: the others offline, the server out,
# the sources reloaded, the others online again.
follows '^*'
"$TOOL" set "$SERVER" > "$T/out" 2> "$T/err"
expect_eq "calls for a followed server" "offline;delete $SERVER;reload sources;online;" "$(calls)"
expect_eq "nothing reported for a selected server" "" "$(cat "$T/err")"

# The others come back online when the server is never selected.
follows '^?'
"$TOOL" set "$SERVER" > "$T/out" 2> "$T/err"
expect_eq "calls for a server not selected" "offline;delete $SERVER;reload sources;online;" "$(calls)"
grep -q "has not selected" "$T/err" || fail "an unselected server is not reported"

# A server another file names is refused, with the file and the line.
printf 'pool pool.example iburst\nsourcedir %s/chrony/sources.d\n# time\nserver %s iburst prefer minpoll 4 maxpoll 6\nserver other.example iburst\n' \
    "$T" "$SERVER" > "$T/chrony/chrony.conf"
cp "$T/chrony/chrony.conf" "$T/conf-before"
rm -f "$OURS"
refused "a server named elsewhere" "already named" set "$SERVER"
grep -q "chrony.conf:4: server $SERVER" "$T/err" || fail "the file and line are not named: $(cat "$T/err")"
cmp -s "$T/chrony/chrony.conf" "$T/conf-before" || fail "a refused set changed chrony.conf"
[ ! -e "$OURS" ] || fail "a refused set wrote the file"
expect_eq "calls of a refused set" "" "$(calls)"

# --take-over comments that line out, keeps the file as it was, and goes on.
"$TOOL" set --take-over "$SERVER" > "$T/out" 2> "$T/err"
expect_eq "the line taken over" "# statusbar-gps-ntp: server $SERVER iburst prefer minpoll 4 maxpoll 6" "$(sed -n 4p "$T/chrony/chrony.conf")"
expect_eq "the other server's line" "server other.example iburst" "$(sed -n 5p "$T/chrony/chrony.conf")"
expect_eq "lines in chrony.conf" 5 "$(wc -l < "$T/chrony/chrony.conf" | tr -d ' ')"
cmp -s "$T/chrony/chrony.conf.before-statusbar-gps-ntp" "$T/conf-before" || fail "the kept file is not the file as it was"
expect_eq "the line written after a take-over" "$LINE" "$(cat "$OURS")"
expect_eq "calls of a take-over" "offline;delete $SERVER;reload sources;online;" "$(calls)"

# A sources file that names the server is taken over too, and a second
# take-over keeps the first copy.
printf 'server %s iburst\n' "$SERVER" > "$T/chrony/sources.d/site.sources"
"$TOOL" set --take-over "$SERVER" > "$T/out" 2> "$T/err"
expect_eq "the sources file taken over" "# statusbar-gps-ntp: server $SERVER iburst" "$(cat "$T/chrony/sources.d/site.sources")"
expect_eq "the sources file kept" "server $SERVER iburst" "$(cat "$T/chrony/sources.d/site.sources.before-statusbar-gps-ntp")"
cmp -s "$T/chrony/chrony.conf.before-statusbar-gps-ntp" "$T/conf-before" || fail "a second take-over replaced the kept file"
calls > /dev/null

# show lists the server lines of every file, and chrony's own list.
"$TOOL" show > "$T/out"
grep -q "statusbar-gps.sources: $LINE" "$T/out" || fail "show lacks the line written"
grep -q "chrony.conf: server other.example iburst" "$T/out" || fail "show lacks chrony.conf's line"
grep -q "pool.example 2 10 377" "$T/out" || fail "show lacks chrony's list"
calls > /dev/null

# remove takes the file away and has chrony reload; a second remove is refused.
"$TOOL" remove > "$T/out"
[ ! -e "$OURS" ] || fail "remove left the file"
expect_eq "calls of remove" "reload sources;" "$(calls)"
refused "nothing to remove" "there is no" remove
refused "remove with a word after it" "takes nothing" remove "$SERVER"

echo "gps_ntp_test: all passed"
