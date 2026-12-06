#!/bin/sh
# Exercise the exact Recovery probe without any real disks.
set -eu
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/Volumes" "$tmp/bin"
target="$tmp/Volumes/Macintosh HD"
installer="$target/Applications/Install macOS Tahoe.app/Contents/Resources/startosinstall"
mkdir -p "$target/macOS Install Data" "$(dirname "$installer")"
printf '#!/bin/sh\nexit 0\n' > "$installer"
chmod +x "$installer"
mkdir -p "$target/Applications/Install macOS Tahoe.app/Contents/SharedSupport"
image="$target/Applications/Install macOS Tahoe.app/Contents/SharedSupport/SharedSupport.dmg"
printf x > "$image"

"$1" > "$tmp/probe.original"
sed "s|/Volumes|$tmp/Volumes|g" "$tmp/probe.original" > "$tmp/setup.sh"
export PATH="$tmp/bin:$PATH"
export FIXTURES="$tmp"
cat > "$tmp/bin/diskutil" <<'STUB'
#!/bin/sh
case "$1:$2" in
    apfs:list)
        [ ! -e "$FIXTURES/broken" ] || exit 1
        cat "$FIXTURES/roles"
        ;;
    info:*) cat "$FIXTURES/info" ;;
    *) exit 1 ;;
esac
STUB
chmod +x "$tmp/bin/diskutil"

probe() { sh "$tmp/setup.sh"; }
reject() {
    if probe; then
        printf 'Unexpectedly accepted: %s\n' "$1" >&2
        exit 1
    fi
}
roles() {
    cat > "$tmp/roles" <<EOF
+-- Container disk5 A
    +-> Volume disk5s1 B
        APFS Volume Disk (Role):   disk5s1 ($1)
EOF
}
info() {
    printf '   Device Identifier:         %s\n   Volume Read-Only:          %s\n' "$1" "$2" > "$tmp/info"
}
roles 'No specific role'
info disk5s1 No
probe

roles System
reject "system volume means installation may already be finished"
roles Data
reject "data volume means installation may already be finished"
roles 'No specific role'
printf '        APFS Volume Disk (Role):   disk5s2 (Data)\n' >> "$tmp/roles"
reject "a different volume in the guest has a Data role"
roles 'No specific role'
info disk5s9 No
reject "replacement device no longer matches the staged disk"
info disk5s1 Yes
reject "target is read-only"
info disk5s1 No
touch "$tmp/broken"
reject "diskutil failed"
rm "$tmp/broken"
mkdir "$tmp/Volumes/MacintoshHD"
reject "two possible target volumes"
rmdir "$tmp/Volumes/MacintoshHD"
rmdir "$target/macOS Install Data"
reject "no staged install directory"
mkdir "$target/macOS Install Data"
chmod -x "$installer"
reject "installer is missing or not executable"

chmod +x "$installer"
: > "$image"
reject "existing installer image is empty"
printf x > "$image"
roles 'No specific role'
printf '        APFS Volume Disk (Role):   disk5s2 (System, Data)\n' >> "$tmp/roles"
reject "a different volume has combined System/Data roles"
roles 'No specific role'
probe
