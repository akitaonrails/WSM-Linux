#!/usr/bin/env bash
# Packages WSML (Subsystem for macOS on Linux) into a self-contained x86_64 AppImage:
#   dist/WSML-x86_64.AppImage
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
BUILD_DIR="$ROOT/build"
APPDIR="$BUILD_DIR/AppDir"
DIST_DIR="$ROOT/dist"
TOOLS_DIR="$ROOT/cache/tools"

mkdir -p "$DIST_DIR" "$TOOLS_DIR"

# 1. Ensure WSML C++ binaries are built
if [[ ! -x "$BUILD_DIR/bin/wsml" || ! -x "$BUILD_DIR/bin/wsmld" || ! -x "$BUILD_DIR/bin/wsml-manager" || ! -x "$BUILD_DIR/bin/wsmllaunch" ]]; then
    echo "[appimage] Building WSML C++ targets..."
    cmake -B "$BUILD_DIR" -S "$ROOT" -G Ninja -DCMAKE_BUILD_TYPE=Release
    cmake --build "$BUILD_DIR" -j
fi

# 2. Ensure upstream reims-vgpu + custom QEMU + reims-ctl are staged
if [[ ! -x "$ROOT/cache/cargo/bin/reims-ctl" || ! -x "$ROOT/runtime/reims-ctl/qemu/current/bin/qemu-system-x86_64" ]]; then
    echo "[appimage] Building upstream reims-vgpu + custom QEMU..."
    bash "$ROOT/packaging/build-reims-linux.sh"
fi

# 3. Fetch official appimagetool if not cached
APPIMAGETOOL="$TOOLS_DIR/appimagetool-x86_64.AppImage"
if [[ ! -x "$APPIMAGETOOL" ]]; then
    echo "[appimage] Downloading official appimagetool-x86_64.AppImage..."
    curl -fL --retry 3 -o "$APPIMAGETOOL.part" \
        "https://github.com/AppImage/appimagetool/releases/download/continuous/appimagetool-x86_64.AppImage"
    chmod +x "$APPIMAGETOOL.part"
    mv "$APPIMAGETOOL.part" "$APPIMAGETOOL"
fi

# 4. Prepare clean AppDir
echo "[appimage] Staging clean AppDir at $APPDIR..."
rm -rf "$APPDIR"
mkdir -p \
    "$APPDIR/usr/bin" \
    "$APPDIR/usr/lib" \
    "$APPDIR/usr/share/wsml/ui" \
    "$APPDIR/usr/share/wsml/guest" \
    "$APPDIR/usr/share/wsml/assets/brand" \
    "$APPDIR/usr/share/wsml/reims-ctl/qemu/current/bin" \
    "$APPDIR/usr/share/wsml/reims-ctl/qemu/current/share/qemu" \
    "$APPDIR/usr/share/wsml/reims-ctl/ambrosia" \
    "$APPDIR/usr/share/wsml/reims-ctl/prebuilt" \
    "$APPDIR/usr/share/wsml/licenses" \
    "$APPDIR/usr/share/metainfo" \
    "$APPDIR/usr/share/icons/hicolor/256x256/apps"

# Copy and strip WSML C++ binaries
for b in wsml wsmld wsml-manager wsmllaunch; do
    cp -f "$BUILD_DIR/bin/$b" "$APPDIR/usr/bin/$b"
    strip --strip-unneeded "$APPDIR/usr/bin/$b"
done

# Copy Rust reims-ctl & reims-util (strip debug info only to preserve embedded .rodata payloads & unwind)
for b in reims-ctl reims-util; do
    cp -f "$ROOT/cache/cargo/bin/$b" "$APPDIR/usr/bin/$b"
    strip --strip-debug "$APPDIR/usr/bin/$b" || true
done

# Copy UI & macOS guest scripts
cp -rf "$ROOT/src/wsm-manager/"* "$APPDIR/usr/share/wsml/ui/"
cp -rf "$ROOT/src/wsm-guest/agent" "$APPDIR/usr/share/wsml/guest/"
cp -rf "$ROOT/src/wsm-guest/provision" "$APPDIR/usr/share/wsml/guest/"
chmod +x "$APPDIR/usr/share/wsml/guest/agent/"*.sh "$APPDIR/usr/share/wsml/guest/provision/"*.sh 2>/dev/null || true

# Copy branding icon
ICON_SRC="$ROOT/assets/brand/wsm-256.png"
[[ -f "$ICON_SRC" ]] || ICON_SRC="$ROOT/src/wsm-manager/wsm.png"
cp -f "$ICON_SRC" "$APPDIR/usr/share/wsml/assets/brand/wsm-256.png"
cp -f "$ICON_SRC" "$APPDIR/usr/share/icons/hicolor/256x256/apps/wsml.png"
cp -f "$ICON_SRC" "$APPDIR/wsml.png"
ln -sfn wsml.png "$APPDIR/.DirIcon"

# Copy custom QEMU (KVM + reims-graphics-pci + PipeWire) & shader compiler
QEMU_SRC="$(realpath "$ROOT/runtime/reims-ctl/qemu/current")"
for qb in qemu-system-x86_64 qemu-system-aarch64 qemu-img reims-vgpu-compile; do
    if [[ -x "$QEMU_SRC/bin/$qb" ]]; then
        cp -f "$QEMU_SRC/bin/$qb" "$APPDIR/usr/share/wsml/reims-ctl/qemu/current/bin/$qb"
        strip --strip-unneeded "$APPDIR/usr/share/wsml/reims-ctl/qemu/current/bin/$qb"
    fi
done
if [[ -d "$QEMU_SRC/libexec" ]]; then
    cp -rf "$QEMU_SRC/libexec" "$APPDIR/usr/share/wsml/reims-ctl/qemu/current/"
    find "$APPDIR/usr/share/wsml/reims-ctl/qemu/current/libexec" -type f -executable -exec strip --strip-unneeded {} + 2>/dev/null || true
fi

# Copy essential x86_64/aarch64 UEFI & BIOS firmwares and keymaps (omitting 180MB of riscv/ppc/s390/sparc ROMs)
QSHARE="$QEMU_SRC/share/qemu"
QSHARE_DST="$APPDIR/usr/share/wsml/reims-ctl/qemu/current/share/qemu"
for pat in \
    "edk2-x86_64*" "edk2-aarch64*" "edk2-arm-vars*" "edk2-i386*" "edk2-licenses.txt" \
    "bios*.bin" "vgabios*.bin" "efi-*.rom" "pxe-*.rom" "kvmvapic.bin" \
    "linuxboot*.bin" "multiboot*.bin" "qboot.rom" "pvh.bin" "keymaps" "firmware"; do
    for item in $QSHARE/$pat; do
        [[ -e "$item" ]] && cp -rf "$item" "$QSHARE_DST/"
    done
done

# Copy ambrosia & prebuilt ReimsGraphics ROM
cp -rf "$ROOT/runtime/reims-ctl/ambrosia/"* "$APPDIR/usr/share/wsml/reims-ctl/ambrosia/" 2>/dev/null || true
cp -rf "$ROOT/runtime/reims-ctl/prebuilt/"* "$APPDIR/usr/share/wsml/reims-ctl/prebuilt/" 2>/dev/null || true

# Bundle self-contained QEMU leaf libraries as fallback (never host GPU/Wayland/GTK/PipeWire/glibc!)
# bz2 and jpeg are here because their sonames differ between distros (Arch: libbz2.so.1.0, Fedora 45: libbz2.so.1).
LEAF_REGEX='^lib(bz2|jpeg|capstone|slirp|fdt|rutabaga_gfx_ffi|virglrenderer|gfxstream_backend|aemu-|spice-server|cacard|usbredirparser|iscsi|nfs|vdeplug|brlapi|sndio|leancrypto|uring|aio|daxctl|ndctl|cbor|xdp|bpf|snappy|lzo2|rdmacm|ibverbs)'
QEMU_STAGED="$APPDIR/usr/share/wsml/reims-ctl/qemu/current/bin"
for qb in qemu-system-x86_64 qemu-system-aarch64 qemu-img; do
    [[ -x "$QEMU_STAGED/$qb" ]] || continue
    # ldd prints "soname => /path/to/lib (0xADDR)"
    while read -r soname arrow libpath _; do
        [[ "$arrow" == "=>" && -f "$libpath" ]] || continue
        if [[ "$soname" =~ $LEAF_REGEX ]]; then
            cp -Lf "$libpath" "$APPDIR/usr/lib/$soname"
            strip --strip-unneeded "$APPDIR/usr/lib/$soname" 2>/dev/null || true
        fi
    done < <(ldd "$QEMU_STAGED/$qb")
done

# Copy open-source license notices
[[ -f "$ROOT/LICENSE" ]] && cp -f "$ROOT/LICENSE" "$APPDIR/usr/share/wsml/licenses/WSML-LICENSE"
for lf in "$ROOT/upstream/reims-vgpu/LICENSE"* "$QSHARE/edk2-licenses.txt"; do
    [[ -f "$lf" ]] && cp -f "$lf" "$APPDIR/usr/share/wsml/licenses/"
done

# Write Desktop Entry & AppStream metadata
cat > "$APPDIR/wsml.desktop" <<'EOF'
[Desktop Entry]
Type=Application
Name=WSML
GenericName=Subsystem for macOS on Linux
Comment=Run macOS applications seamlessly on Linux and Hyprland with Vulkan GPU acceleration
Exec=wsml-manager
Icon=wsml
Terminal=false
Categories=System;Emulator;
StartupWMClass=wsml
EOF

cat > "$APPDIR/usr/share/metainfo/wsml.appdata.xml" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<component type="desktop-application">
  <id>io.wsml.WSML</id>
  <metadata_license>CC0-1.0</metadata_license>
  <project_license>GPL-2.0-or-later AND MIT</project_license>
  <name>WSML</name>
  <summary>Subsystem for macOS on Linux &amp; Hyprland</summary>
  <description>
    <p>Run macOS applications in individual native Wayland windows on Linux with KVM virtualization and Metal-over-Vulkan GPU acceleration.</p>
  </description>
  <launchable type="desktop-id">wsml.desktop</launchable>
</component>
EOF

# Write AppRun entrypoint
cat > "$APPDIR/AppRun" <<'EOF'
#!/usr/bin/env bash
set -e
APPDIR="${APPDIR:-$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)}"
export APPDIR
export WSML_BUNDLE_ROOT="$APPDIR/usr/share/wsml"
export PATH="$APPDIR/usr/bin:$PATH"
# Append bundled QEMU leaf libs AFTER host /usr/lib so host Vulkan/Wayland/GTK/PipeWire always take priority
export LD_LIBRARY_PATH="${LD_LIBRARY_PATH:+$LD_LIBRARY_PATH:}$APPDIR/usr/lib"

case "${1:-}" in
    --cli)
        shift
        exec "$APPDIR/usr/bin/wsml" "$@"
        ;;
    doctor|vm-cmd|inspect|apps|import|launch|register-shell|relink-shortcuts|uninstall|qmp|qmp-status|qmp-type|qmp-dump|qmp-reset-hold|bench|compositor-verify|audio-verify|--help|-h)
        exec "$APPDIR/usr/bin/wsml" "$@"
        ;;
    --daemon)
        shift
        exec "$APPDIR/usr/bin/wsmld" "$@"
        ;;
    --launch)
        shift
        exec "$APPDIR/usr/bin/wsmllaunch" "$@"
        ;;
    --install|--background|--pick-file|open)
        exec "$APPDIR/usr/bin/wsmllaunch" "$@"
        ;;
    --integrate)
        exec "$APPDIR/usr/bin/wsml" register-shell
        ;;
    *)
        export WEBKIT_DISABLE_DMABUF_RENDERER="${WEBKIT_DISABLE_DMABUF_RENDERER:-1}"
        exec "$APPDIR/usr/bin/wsml-manager" "$@"
        ;;
esac
EOF
chmod +x "$APPDIR/AppRun"

# 5. Security & driver-isolation audit on AppDir before building SquashFS AppImage
echo "[appimage] Auditing AppDir for forbidden host drivers or personal runtime state..."
FORBIDDEN="$(find "$APPDIR" \( \
    -name '*.qcow2' -o \
    -name 'id_ed25519*' -o \
    -name 'apps.json' -o \
    -name 'share-token' -o \
    -name 'libvulkan.so*' -o \
    -name 'libwayland-*.so*' -o \
    -name 'libGL*.so*' -o \
    -name 'libEGL*.so*' -o \
    -name 'libc.so*' -o \
    -name 'libstdc++.so*' \
\) -print)"
if [[ -n "$FORBIDDEN" ]]; then
    echo "[appimage] ERROR: Forbidden files found in AppDir:" >&2
    echo "$FORBIDDEN" >&2
    exit 1
fi

echo "[appimage] Staged AppDir size:"
du -sh "$APPDIR" "$APPDIR/usr/bin" "$APPDIR/usr/lib" "$APPDIR/usr/share/wsml"

# 6. Build dist/WSML-x86_64.AppImage
OUT_APPIMAGE="$DIST_DIR/WSML-x86_64.AppImage"
rm -f "$OUT_APPIMAGE"
echo "[appimage] Packing $OUT_APPIMAGE..."
ARCH=x86_64 APPIMAGE_EXTRACT_AND_RUN=1 "$APPIMAGETOOL" --no-appstream "$APPDIR" "$OUT_APPIMAGE"
chmod +x "$OUT_APPIMAGE"

ls -lh "$OUT_APPIMAGE"
echo "[appimage] SUCCESS: Built $OUT_APPIMAGE"
