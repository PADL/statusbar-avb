#!/bin/sh
# Test of packaging/bin/statusbar-avb-entity against a scratch /etc, stand-in
# entity programs and a stand-in systemctl that records its calls. No systemd,
# network or root needed. Usage: entity_selector_test.sh <avb source dir>
set -eu

SRC="${1:?usage: $0 <avb source dir>}"
TOOL="$SRC/packaging/bin/statusbar-avb-entity"
T=$(mktemp -d "${TMPDIR:-/tmp}/entity-selector.XXXXXX")
trap 'rm -rf "$T"' EXIT

fail() {
    echo "FAIL: $*" >&2
    exit 1
}
expect_eq() {  # expect_eq <what> <expected> <actual>
    [ "$2" = "$3" ] || fail "$1: expected [$2], got [$3]"
}

mkdir -p "$T/etc" "$T/bin" "$T/run-systemd"
cp "$SRC/packaging/etc/node.conf" "$T/etc/node.conf"
for program in statusbar-avb-audio-io statusbar-avb-tones statusbar-avb-tone-generator statusbar-avb-added; do
    printf '#!/bin/sh\necho "%s $*"\n' "$program" > "$T/bin/$program"
    chmod +x "$T/bin/$program"
done
printf '#!/bin/sh\necho "$*" >> "%s/systemctl.log"\n' "$T" > "$T/systemctl"
chmod +x "$T/systemctl"

export STATUSBAR_AVB_ETC="$T/etc"
export STATUSBAR_AVB_ENTITIES="$SRC/packaging/share/entities.list"
export STATUSBAR_AVB_BINDIR="$T/bin"
export SYSTEMCTL="$T/systemctl"
running() { export SYSTEMD_RUN_DIR="$T/run-systemd"; }
chroot_like() { export SYSTEMD_RUN_DIR="$T/no-systemd-here"; }
calls() { cat "$T/systemctl.log" 2>/dev/null | tr '\n' ';'; rm -f "$T/systemctl.log"; }
entity() { "$TOOL" "$@"; }

# The shipped node.conf selects nothing, and so does a missing one.
expect_eq "shipped selection" none "$(entity show)"
mv "$T/etc/node.conf" "$T/etc/node.conf.shipped"
expect_eq "missing node.conf" none "$(entity show)"
mv "$T/etc/node.conf.shipped" "$T/etc/node.conf"
entity list | grep -q '^\* none ' || fail "list does not mark none as selected"

# set on a running system: the other entity units off, the node unit on and restarted.
running
entity set tone-generator > /dev/null
expect_eq "selection after set" tone-generator "$(entity show)"
expect_eq "systemctl calls for set" \
    "disable statusbar-avb-entity.service statusbar-avb-tone-generator.service;enable statusbar-avb-node.service;restart statusbar-avb-node.service;" \
    "$(calls)"
entity list | grep -q '^\* tone-generator ' || fail "list does not mark tone-generator as selected"
entity list | grep -q "$T/etc/tone-generator.toml" || fail "list does not show tone-generator's configuration"

# run execs the selected kind's program with its configuration.
expect_eq "run" "statusbar-avb-tone-generator --config-load=$T/etc/tone-generator.toml" "$(entity run)"

# An unknown kind is refused and changes nothing.
if entity set no-such-kind > /dev/null 2>&1; then fail "set accepted an unknown kind"; fi
expect_eq "selection after a refused set" tone-generator "$(entity show)"
expect_eq "systemctl calls for a refused set" "" "$(calls)"

# Without systemd running (an image's chroot), set enables and restarts nothing.
chroot_like
entity set audio-io > /dev/null
expect_eq "systemctl calls for set in a chroot" \
    "disable statusbar-avb-entity.service statusbar-avb-tone-generator.service;enable statusbar-avb-node.service;" \
    "$(calls)"
expect_eq "run audio-io" "statusbar-avb-audio-io --config-load=$T/etc/entity.toml" "$(entity run)"

# Two kinds may run one program, each with its own configuration.
entity set audio-aaf > /dev/null
calls > /dev/null
expect_eq "run audio-aaf" "statusbar-avb-audio-io --config-load=$T/etc/audio-aaf.toml" "$(entity run)"
entity list | grep -q "$T/etc/audio-aaf.toml" || fail "list does not show audio-aaf's configuration"
entity set audio-tones-aaf > /dev/null
calls > /dev/null
expect_eq "run audio-tones-aaf" "statusbar-avb-audio-io --config-load=$T/etc/audio-tones-aaf.toml" "$(entity run)"
entity set tones > /dev/null
calls > /dev/null
expect_eq "run tones" "statusbar-avb-tones --config-load=$T/etc/tones.toml" "$(entity run)"

# set none disables the node unit and stops it; run then exits successfully.
running
entity set none > /dev/null
expect_eq "selection after set none" none "$(entity show)"
expect_eq "systemctl calls for set none" "disable statusbar-avb-node.service;stop statusbar-avb-node.service;" "$(calls)"
entity run > /dev/null || fail "run with none selected failed"

# A hand edit is read as written, quotes and spaces included.
printf '# edited\nENTITY = "audio-io"\n' > "$T/etc/node.conf"
expect_eq "hand-edited selection" audio-io "$(entity show)"

# A selection the registry does not list fails to run.
printf 'ENTITY=gone\n' > "$T/etc/node.conf"
if entity run > /dev/null 2>&1; then fail "run started an unlisted kind"; fi

# --- entities.d: the kinds of other packages ---
lists() { ls "$SRC"/packaging/share/entities.list "$SRC"/packaging/share/entities.d/*.list; }
export STATUSBAR_AVB_ENTITIES_D="$T/entities.d"
mkdir -p "$T/entities.d"
shipped=$(entity list | grep -c '^[ *] [a-z]')

# A list there adds its kinds after the package's own; other files are not read.
printf '# another package\nadded  statusbar-avb-added  added.toml  a kind of another package\n' > "$T/entities.d/added.list"
printf 'unread  statusbar-avb-added  unread.toml  not a list\n' > "$T/entities.d/README"
expect_eq "kinds with a list added" "$((shipped + 1))" "$(entity list | grep -c '^[ *] [a-z]')"
running
entity set added > /dev/null
calls > /dev/null
expect_eq "run of an added kind" "statusbar-avb-added --config-load=$T/etc/added.toml" "$(entity run)"
if entity set unread > /dev/null 2>&1; then fail "set accepted a kind from a file that is not a list"; fi

# A kind the package's list names keeps its line there.
printf 'tones  statusbar-avb-added  added.toml  a second line for tones\n' > "$T/entities.d/zz.list"
entity set tones > /dev/null
calls > /dev/null
expect_eq "run of a kind named twice" "statusbar-avb-tones --config-load=$T/etc/tones.toml" "$(entity run)"

# With the list gone, the selection it added fails to run.
printf 'ENTITY=added\n' > "$T/etc/node.conf"
rm "$T/entities.d/added.list" "$T/entities.d/zz.list"
if entity run > /dev/null 2>&1; then fail "run started a kind whose list is gone"; fi
unset STATUSBAR_AVB_ENTITIES_D

# --- interface: the network interface every configuration and gPTP name ---
cp "$SRC"/packaging/etc/*.toml "$T/etc/"
printf '# defaults\nPTP_INTERFACE=eth0\nSTEP_THRESHOLD=1.0\n' > "$T/gptp"
mkdir -p "$T/net/eth0" "$T/net/end0" "$T/net/lo"
export STATUSBAR_GPTP_DEFAULTS="$T/gptp"
export STATUSBAR_NET_DIR="$T/net"
configs() { lists | xargs grep -hvE '^[[:space:]]*(#|$)' | awk '{ print $3 }' | sort -u; }
named() { entity interface | awk '{ print $NF }' | sort -u | tr '\n' ' '; }

# As shipped, every configuration and gPTP name eth0.
expect_eq "shipped interfaces" "eth0 " "$(named)"
expect_eq "lines of interface" "$(($(configs | wc -l) + 1))" "$(entity interface | wc -l | tr -d ' ')"

# On a running system each file has one line changed, and the units that run are restarted.
running
calls > /dev/null
entity interface end0 > /dev/null
for config in $(configs); do
    expect_eq "$config interface" 'interface = "end0"' "$(grep '^interface' "$T/etc/$config")"
    expect_eq "$config lines changed" 1 "$(diff "$SRC/packaging/etc/$config" "$T/etc/$config" | grep -c '^>')"
done
expect_eq "gPTP defaults" "# defaults;PTP_INTERFACE=end0;STEP_THRESHOLD=1.0;" "$(tr '\n' ';' < "$T/gptp")"
expect_eq "systemctl calls for interface" \
    "try-restart gptp.service statusbar-avb-node.service statusbar-avb-entity.service statusbar-avb-tone-generator.service;" \
    "$(calls)"
expect_eq "interfaces after" "end0 " "$(named)"
# A second interface is left as it is.
grep -q '^# interface_1 = "eth1"' "$T/etc/am824-aaf-bridge.toml" || fail "interface changed interface_1"

# Asked for the interface in force, it changes and restarts nothing.
entity interface end0 > /dev/null
expect_eq "systemctl calls for the interface in force" "" "$(calls)"

# An interface that is not there, and a name that could not be one, are refused and change nothing.
for bad in eth9 "en 0" "a/b" "" 0123456789abcdef; do
    if entity interface "$bad" > /dev/null 2>&1; then fail "interface accepted [$bad]"; fi
done
if entity interface end0 eth0 > /dev/null 2>&1; then fail "interface accepted two names"; fi
expect_eq "interfaces after refusals" "end0 " "$(named)"
expect_eq "systemctl calls for refused interfaces" "" "$(calls)"

# In a chroot the interface need not exist, and nothing is restarted.
chroot_like
entity interface enp1s0 > /dev/null
expect_eq "interfaces set in a chroot" "enp1s0 " "$(named)"
# A name that could not be an interface's is refused there too.
for bad in "en 0" "a/b" 0123456789abcdef; do
    if entity interface "$bad" > /dev/null 2>&1; then fail "interface accepted [$bad] in a chroot"; fi
done
expect_eq "interfaces after refusals in a chroot" "enp1s0 " "$(named)"
expect_eq "systemctl calls for interface in a chroot" "" "$(calls)"

# Without gPTP's defaults file the configurations are still set. A line written by hand is
# replaced whole, a key of the same name in a section is not, and a file with no such line is left.
rm "$T/gptp"
printf 'interface="eth7"   # by hand\n[ptp]\ninterface = "kept"\n' > "$T/etc/tones.toml"
printf '# no interface here\n[ptp]\ninterface = "kept"\n' > "$T/etc/entity.toml"
entity interface end0 > /dev/null 2> "$T/interface.err"
expect_eq "a line written by hand" 'interface = "end0";[ptp];interface = "kept";' "$(tr '\n' ';' < "$T/etc/tones.toml")"
expect_eq "a file with no line" '# no interface here;[ptp];interface = "kept";' "$(tr '\n' ';' < "$T/etc/entity.toml")"
grep -q 'entity.toml has no top-level interface line' "$T/interface.err" || fail "a file with no interface line was not said"

# A registry names only configurations its package ships and programs it builds.
# A configuration dpkg is not told of is replaced, edits and all, by an upgrade.
# check_registry <list> <the conffiles of its package>
check_registry() {
    grep -vE '^[[:space:]]*(#|$)' "$1" | while read -r kind program config description; do
        [ -f "$SRC/packaging/etc/$config" ] || fail "$kind: packaging/etc/$config does not exist"
        # The formatter may break a target's properties over two lines.
        tr '\n' ' ' < "$SRC/statusbar/avb_entity/CMakeLists.txt" | grep -Eq "OUTPUT_NAME[[:space:]]+$program\)" ||
            fail "$kind: no target builds $program"
        [ -n "$description" ] || fail "$kind: no description"
        grep -qx "/etc/statusbar-avb/$config" "$2" || fail "$kind: $2 does not name $config"
    done
}
check_registry "$SRC/packaging/share/entities.list" "$SRC/packaging/deb/conffiles"
for list in "$SRC"/packaging/share/entities.d/*.list; do
    check_registry "$list" "$SRC/packaging/deb/$(basename "$list" .list)/conffiles"
done

echo "entity selector: all checks passed"
