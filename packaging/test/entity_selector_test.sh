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
for program in statusbar-avb-audio-io statusbar-avb-tones statusbar-avb-tone-generator; do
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

# The registry names only configurations the package ships and programs it builds.
grep -vE '^[[:space:]]*(#|$)' "$SRC/packaging/share/entities.list" | while read -r kind program config description; do
    [ -f "$SRC/packaging/etc/$config" ] || fail "$kind: packaging/etc/$config does not exist"
    # The formatter may break a target's properties over two lines.
    tr '\n' ' ' < "$SRC/statusbar/avb_entity/CMakeLists.txt" | grep -Eq "OUTPUT_NAME[[:space:]]+$program\)" ||
        fail "$kind: no target builds $program"
    [ -n "$description" ] || fail "$kind: no description"
done

echo "entity selector: all checks passed"
