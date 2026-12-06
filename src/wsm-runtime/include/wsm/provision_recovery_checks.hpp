#pragma once

namespace wsm::runtime::detail {

// A stale retry receipt cannot override evidence of completed Recovery setup.
constexpr bool should_retry_staged_install(bool receipt, bool verified, bool configured) {
    return receipt && !verified && !configured;
}

// This must succeed only for a safely identifiable staging volume. An unknown
// layout or diskutil error is not permission to rerun the installer. On success,
// V and A are the unambiguous volume and existing installer in the same shell.
inline constexpr const char* staged_install_probe =
    "V=; for c in '/Volumes/Macintosh HD' /Volumes/MacintoshHD; do "
    "[ -d \"$c\" ] || continue; [ -z \"$V\" ] || exit 1; V=$c; done; "
    "[ -n \"$V\" ] && [ -d \"$V/macOS Install Data\" ] || exit 1; "
    "I=$(diskutil info \"$V\") || exit 1; "
    "printf '%s\\n' \"$I\" | grep -Eq '(Volume Read-Only|Read-Only Volume): *No' || exit 1; "
    "D=$(printf '%s\\n' \"$I\" | awk '/Device Identifier:/ {print $NF; exit}'); "
    "[ -n \"$D\" ] || exit 1; "
    "R=$(diskutil apfs list) || exit 1; "
    "printf '%s\\n' \"$R\" | awk -v d=\"$D\" '/APFS Volume Disk \\(Role\\):/ { "
    "if ($0 ~ /\\([^()]*[[:space:],](System|Data)([[:space:],]|\\))/ || "
    "$0 ~ /\\((System|Data)([[:space:],]|\\))/) unsafe = 1; "
    "if ($0 ~ /\\(No specific role\\)[[:space:]]*$/) "
    "for (i=1;i<=NF;i++) if ($i==d) staged=1 "
    "} END {exit !staged || unsafe}' || exit 1; "
    "A=; for c in \"$V\"/Applications/Install\\ macOS*.app; do "
    "[ -x \"$c/Contents/Resources/startosinstall\" ] && "
    "[ -s \"$c/Contents/SharedSupport/SharedSupport.dmg\" ] || continue; "
    "[ -z \"$A\" ] || exit 1; A=$c; done; [ -n \"$A\" ]";

} // namespace wsm::runtime::detail
