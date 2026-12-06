<p align="center"><img src="assets/branding/wsm-icon.png" width="128" alt="WSML icon"></p>
<h1 align="center">WSML</h1>
<p align="center"><strong>Subsystem for macOS on Linux</strong><br>Run macOS applications in individual native Wayland windows — built for Linux, Hyprland &amp; Omarchy.</p>
<p align="center"><img src="assets/branding/release-badge.svg" alt="Release 0.3.1 AppImage"> <img src="assets/branding/platform-badge.svg" alt="Linux Wayland x86_64"> <img src="assets/branding/runtime-badge.svg" alt="macOS Tahoe"></p>

**WSML** brings macOS applications directly onto your Linux Wayland desktop. Inspired by the seamless application model of WSM/WSL, WSML manages a headless KVM-virtualized macOS Tahoe runtime with **Metal-over-Vulkan GPU acceleration (`reims-vgpu`)** and streams each macOS application into its own rootless Wayland + Vulkan surface alongside your native Linux windows.

After a one-time automated setup (which downloads macOS directly from Apple on your machine), install any `.dmg`, `.pkg`, `.mpkg`, `.zip`, or `.app` via drag-and-drop or file-manager double-click. Installed Mac apps appear in your Linux app launcher (`Super + Space` on Omarchy/Hyprland) with native icons, per-app Wayland `app_id`s (`wsml.app.<bundle_id>`), bidirectional Wayland clipboard sync, PipeWire audio, and host filesystem sharing at `~/Linux`.

[Quick Start](#quick-start) · [Features](#features) · [Hyprland & Omarchy](#hyprland--omarchy) · [Performance](docs/PERFORMANCE.md) · [Architecture](docs/ARCHITECTURE.md) · [Hyprland Guide](docs/HYPRLAND.md) · [Building from Source](#building-from-source)

---

## Features

- **Rootless Wayland + Vulkan windows** — Each macOS application opens in its own `xdg_toplevel` Wayland window (with `xdg_popup` menus/sheets and premultiplied-alpha rounded corners), never trapping you inside a full macOS desktop window.
- **Metal-to-Vulkan GPU acceleration** — Bundles `reims-vgpu` (`reims-graphics-pci` + `reims-vgpu-compile`) to expose Apple Metal APIs inside macOS backed directly by your host discrete Vulkan 1.3+ GPU (NVIDIA / AMD RADV).
- **First-class Hyprland & Omarchy integration** — Dynamic Hyprland 0.56+ Lua window rules (`float` by default with rounded macOS chrome, or optional `Tile` mode that resizes macOS windows to match Hyprland splits), `xdg-toplevel-icon-v1` icons, XDG Desktop Portal file pickers, and automatic Omarchy theme accent synchronization.
- **Smart keyboard mapping** — Maps Linux `Ctrl` to macOS `Command` (`⌘`) by default so `Ctrl+C`, `Ctrl+V`, `Ctrl+S`, and `Ctrl+W` work naturally inside Mac apps while `Super` remains 100% free for Hyprland workspace/window keybindings (toggleable in Settings).
- **App Library, Drag-and-Drop & Mac App Store sync** — Native GTK3 + WebKitGTK (`webkit2gtk-4.1`) manager app supporting `.dmg`, `.pkg`, `.mpkg`, `.zip`, and `.app` packages, built-in Safari & App Store shortcuts, and automatic desktop launcher creation for apps installed via the Mac App Store.
- **Desktop integration** — Bidirectional Wayland clipboard (`ext-data-control-v1` + `wl-clipboard` fallback), low-latency PipeWire audio (`virtio-sound-pci` + `libpulse-simple`), and authenticated localhost WebDAV host sharing (`~/Linux/Home`, `~/Linux/Shared`, `~/Linux/Mounts`).
- **Warm sleep & automatic disk compaction** — Pauses vCPUs to 0% CPU when no Mac app windows are open, wakes in ~2 seconds when you launch an app, and reclaims unused APFS space offline with `qemu-img` `zstd` compression.
- **Single-file AppImage** — Ships as a self-contained ~54 MB `WSML-x86_64.AppImage` bundling `wsml`, `wsmld`, `wsml-manager`, `wsmllaunch`, `reims-ctl`, `reims-util`, and the custom `reims-vgpu` QEMU build while linking directly against your host's Vulkan, Wayland, and PipeWire drivers.

---

## Quick Start

### System Requirements

- **OS & Kernel:** x86_64 Linux with **kernel ≥ 7.2** (setup refuses older kernels: before 7.2 the kernel hands AMD GPUs the wrong guest memory pages). Tested on Arch Linux / Omarchy `7.2.15`, Hyprland `0.56+`.
- **Virtualization:** AMD-V or Intel VT-x enabled in BIOS/UEFI, `/dev/kvm` and `/dev/udmabuf` accessible (`kvm` group).
- **GPU:** Discrete or modern integrated **Vulkan 1.3+** GPU supporting `VK_KHR_wayland_surface` and `VK_KHR_external_memory_fd` (NVIDIA 555+ proprietary/open-kernel driver or Mesa RADV).
- **Desktop & Runtime Libraries:** Wayland compositor (Hyprland, Sway, KDE Plasma, GNOME), PipeWire (`pipewire-pulse`), `gtk3`, `webkit2gtk-4.1`, `openssh` (`ssh`/`scp`), `7zip` or `libarchive` (`bsdtar`), `fuse2`/`fuse3`.
- **Memory & Storage:** 16 GB RAM minimum (32+ GB recommended) and **~80 GB free SSD/NVMe space**. See [Resource Usage](#resource-usage) for measured numbers.

#### Resource Usage

Measured on the reference machine (32 threads, 94 GB RAM, RTX 5090, Omarchy) with macOS Tahoe 26.7.3 freshly set up and idle at the WSML manager:

| Resource | Used | Notes |
| --- | --- | --- |
| **Guest RAM** | 16 GiB, reserved up front | WSML gives macOS a third of the host's RAM, clamped to 5–16 GiB. QEMU preallocates all of it while macOS runs, even when idle, so plan for it as a fixed cost. |
| **VM process total** | ~18 GiB resident | Guest RAM plus ~1.3 GiB of QEMU, reims-vgpu and GPU driver overhead. |
| **WSML itself** | ~0.9 GiB | Manager window with its WebKit processes ~0.7 GiB; background service `wsmld` ~0.16 GiB. Closing the manager window frees its share. |
| **vCPUs** | 8 | 8 on hosts with 24+ threads, 6 with 12+, 4 with 8+, otherwise 2. |
| **CPU while idle** | ~0.1–0.2 of one core | QEMU ~8% of a core, manager ~15% of a core with its WebKit process. Installing macOS and running apps use much more. |
| **GPU memory** | ~1.4 GiB VRAM | Used by the VM through reims-vgpu while idle; grows with what Mac apps draw. |
| **Disk: macOS system** | 54 GB | `runtime/reims-ctl/vms`, a growing qcow2 image with a 128 GiB limit. Mac apps you install add to it. |
| **Disk: macOS installer** | 19 GB | `runtime/reims-ctl/installers`, kept so a reinstall skips the download. Delete it from **Remove macOS support** (or by hand) if you need the space. |
| **Disk: total** | ~73 GB | Under `~/.local/share/wsml` (or `$WSML_ROOT`). |

`wsml doctor` reports the host's KVM, GPU and free-storage readiness before you start.
It returns a nonzero exit status if required KVM, kernel, udmabuf or hardware Vulkan checks fail. See `hardware_issues` in the JSON report for details.

#### Arch Linux / Omarchy Prerequisites

```bash
sudo pacman -S --needed gtk3 webkit2gtk-4.1 wayland libxkbcommon vulkan-icd-loader \
  libpulse pipewire-pulse wl-clipboard openssh libarchive 7zip fuse2
sudo usermod -aG kvm "$USER"
```

Ensure `/dev/udmabuf` is accessible to the `kvm` group (for `reims-vgpu` zero-copy shared guest memory) and `vm.max_map_count` is high enough:

```bash
echo 'KERNEL=="udmabuf", GROUP="kvm", MODE="0660"' | sudo tee /etc/udev/rules.d/99-wsml-udmabuf.rules
sudo udevadm control --reload-rules && sudo udevadm trigger
echo 'vm.max_map_count = 1048576' | sudo tee /etc/sysctl.d/99-wsml-vgpu.conf
sudo sysctl --system
```

### Installing

- **Arch Linux / Omarchy (AUR):** `yay -S wsml-bin` (or `paru -S wsml-bin`), then run `wsml`. Every `wsml` subcommand below works the same way, for example `wsml doctor`.
- **Any distribution:** download `WSML-x86_64.AppImage` from the [latest release](https://github.com/akitaonrails/WSM-Linux/releases/latest), then follow the steps below. The AppImage is built on Arch Linux, so it needs an up-to-date distribution (a recent glibc, GTK 3 and WebKitGTK 4.1).

Releases are built by GitHub Actions (`.github/workflows/release.yml`) whenever a `v*` tag is pushed: the workflow builds the AppImage in a clean Arch container (`packaging/ci/build-appimage-arch.sh`), attaches it with its SHA-256 to the GitHub release, and updates the `wsml-bin` AUR package (`packaging/aur/`).

### Running the AppImage

```bash
chmod +x dist/WSML-x86_64.AppImage

# 1. Verify KVM, udmabuf, Vulkan GPU, and Wayland readiness
./dist/WSML-x86_64.AppImage doctor

# 2. Register .dmg / .pkg MIME handlers and app launcher entry (~/.local/share/applications/wsml.desktop)
./dist/WSML-x86_64.AppImage --integrate

# 3. Launch WSML Manager (opens the first-time macOS Tahoe Setup Wizard automatically)
./dist/WSML-x86_64.AppImage
```

> **Zero Apple redistribution:** WSML never distributes macOS images, firmware dumps, or proprietary Apple binaries. During setup, `reims-util` downloads macOS Tahoe Recovery directly from Apple's servers onto your local storage (`~/.local/share/wsml` or `$WSML_ROOT`).

---

## CLI Reference

Both the standalone `wsml` binary and `WSML-x86_64.AppImage` accept all diagnostic and management subcommands:

| Command | Description |
| --- | --- |
| `wsml doctor` | Probe `/dev/kvm` VM+vCPU creation, `/dev/udmabuf`, Vulkan 1.3+ GPU, Hyprland/Wayland, and free storage (JSON). |
| `wsml bench` | Measure Wayland + Vulkan `RootlessCompositor` 1080p full-frame and 128×64 dirty-rect presentation latency & FPS. |
| `wsml compositor-verify` | Open a test hardware Vulkan surface on Wayland, present a test pattern, and verify window lifecycle. |
| `wsml audio-verify` | Verify PipeWire (`libpulse-simple`) 48 kHz float32 stereo audio output. |
| `wsml apps` | List all installed macOS applications registered in WSML (JSON). |
| `wsml inspect <path>` | Inspect a macOS `.app` bundle or Mach-O binary (`x86_64`, `arm64`, or `universal`). |
| `wsml open <file>` | Install a `.dmg`, `.pkg`, `.mpkg`, `.zip`, or `.app` into the macOS runtime and create its `.desktop` launcher. |
| `wsml launch <bundle_id>` | Wake the macOS runtime if needed and launch an installed Mac app in its own Wayland window. |
| `wsml register-shell` | Register Freedesktop MIME types (`.dmg`, `.pkg`, `.mpkg`) and `wsml.desktop`. |
| `wsml relink-shortcuts` | Regenerate `~/.local/share/applications/wsml.app.*.desktop` entries and hicolor PNG icons. |
| `wsml uninstall --dry-run` | List exactly what removing macOS support would delete and what it leaves in place (read-only). |

---

## Removing macOS Support

Open **Settings → Troubleshooting → Remove macOS support** (or **Remove macOS support…** at the bottom of the setup window). WSML lists every item it will delete with its size, and you confirm by typing `REMOVE`. Removal stops a running setup, force-stops the macOS runtime, and then deletes:

- the macOS virtual machine, its settings, sign-in key and logs, and (optionally) the downloaded installer;
- the WSML and Mac-app launcher entries, icons, `.dmg`/`.pkg` file types, the login autostart entry, and WSML's entries in `~/.config/mimeapps.list` (other apps' entries are kept).

It only removes paths WSML creates, never follows symbolic links, and lists anything else it finds instead of deleting it. The shared folder is kept unless you tick its option, because it may contain your own files. In a source checkout the build outputs (`runtime/reims-ctl/qemu`, `cache/cargo`, build logs) are kept. Afterwards WSML's background service exits; delete the AppImage itself to finish. Preview the list from a terminal with `wsml uninstall --dry-run`.

---

## How GPU Acceleration Works

macOS only ships drivers for Apple's own GPUs and a few older AMD and Intel ones, so a normal macOS VM draws everything on the CPU, and GPU passthrough only works with an AMD card macOS still supports. WSML instead uses [reims-vgpu](https://github.com/steelbrain/reims-vgpu), a virtual GPU with its own macOS drivers that forwards Metal to your GPU's Vulkan driver:

```
 macOS guest                              Linux host
 ───────────                              ──────────
 Mac app (Metal API calls)
    │
 reims Metal bundle  ── serializes Metal calls into a command stream
    │
 reims kexts (drive a virtual PCI device, 1234:5247)
    │  command rings in guest memory shared through /dev/udmabuf (no copies)
 ═══╪══════════════ QEMU device: reims-graphics-pci ═══════════
    ▼
 libreims_vgpu  →  metal2vulkan (a Metal-shaped runtime on Vulkan)
    ▼
 host Vulkan driver (NVIDIA / AMD RADV)  →  your GPU
```

- The guest drivers are loaded through the VM's OpenCore image, so nothing is installed inside macOS. To macOS the device is a Metal 3 GPU named after your host GPU.
- `/dev/udmabuf` and Linux 7.2+ are required because the guest's memory is handed to the GPU directly; older kernels give AMD GPUs the wrong pages.
- WSML then streams each Mac app's windows into separate native Wayland windows through its own Vulkan compositor, instead of showing the whole macOS desktop.
- It is a translation layer, not Apple's driver: most apps and the desktop run accelerated, while unusual Metal features can differ or be missing. See reims-vgpu's `docs/accuracy-ledger.md` and `docs/known-issues.md`.

---

## Hyprland & Omarchy

WSML detects Hyprland automatically (`$HYPRLAND_INSTANCE_SIGNATURE`) and applies non-destructive runtime Lua rules (`hl.window_rule`) for `wsml.app.*` windows:

- **Float mode (default):** Mac apps float cleanly with `border_size = 0`, `no_blur = true`, and premultiplied-alpha transparency so macOS's native rounded corners, traffic-light buttons, and unified toolbars look crisp without rectangular shadow artifacts. Dragging any smooth titlebar region invokes native Wayland `xdg_toplevel_move`.
- **Tile mode (optional):** Toggle **Hyprland windows → Tile** in WSML Settings (`runtime/config/hyprland-tile`) to let Hyprland tile Mac apps alongside terminals and browsers; WSML forwards `xdg_toplevel.configure` dimensions into macOS Accessibility (`System Events`) to resize the guest window live.

See [docs/HYPRLAND.md](docs/HYPRLAND.md) for optional static Hyprland 0.56+ Lua config snippets, fractional scaling notes, and shortcut customization.

---

## Performance

Measured on **Omarchy / Arch Linux (`7.2.15-4-omarchy`)**, Hyprland `0.56.2`, AMD Ryzen 9 7950X3D, **NVIDIA GeForce RTX 5090**, NVMe SSD:

| Measurement | Result |
| --- | --- |
| Wayland + Vulkan dirty-rect present (live Hyprland 4K@240Hz swapchain) | **4.83 ms p50** (181.7 FPS) |
| Wayland + Vulkan 1080p full-frame present (live Hyprland swapchain) | **5.23 ms p50** (138.1 FPS) |
| Raw Vulkan staging → VRAM persistent canvas transfer (128×64 dirty rect) | **0.60 ms p50** (893.9 FPS) |
| Raw Vulkan staging → VRAM persistent canvas transfer (1080p full frame) | **2.64 ms p50** (473.0 FPS) |
| Resume from paused state to app launch | ~2.0–2.5 seconds |
| Compacted macOS Tahoe runtime disk (`zstd` qcow2) | ~18.7 GB |

See [docs/PERFORMANCE.md](docs/PERFORMANCE.md) for detailed architecture and benchmark notes.

---

## Project Structure

- [`src/wsm-core`](src/wsm-core) — Linux KVM + `/dev/udmabuf` + Vulkan 1.3+ hardware prober, XDG/AppImage path resolver, `AF_UNIX` QMP client/session, and QEMU KVM command builder.
- [`src/wsm-compositor`](src/wsm-compositor) — Native Wayland (`xdg-shell`, `viewporter`, `fractional-scale-v1`, `xdg-toplevel-icon-v1`, `xdg-activation-v1`) + Vulkan (`VK_KHR_wayland_surface`) rootless compositor and Linux evdev → QCode/CGKeyCode input mapper.
- [`src/wsm-services`](src/wsm-services) — Wayland `ext-data-control-v1` clipboard bridge, PipeWire (`libpulse-simple`) float32 audio bridge, and traversal-hardened shared folder validator.
- [`src/wsm-runtime`](src/wsm-runtime) — `wsmld` HTTP/lifecycle daemon, `WindowStreamer`, headless macOS Tahoe `Provisioner`, `AppInstaller`, localhost `WebDavServer` (`~/Linux`), Freedesktop `.desktop`/MIME integration, `wsml` CLI, `wsmllaunch`, and GTK3 + WebKitGTK `wsml-manager`.
- [`src/wsm-manager`](src/wsm-manager) — App library and unattended setup wizard UI.
- [`src/wsm-guest`](src/wsm-guest) — Guest-side macOS Tahoe provisioning, app installation, trim, and APFS free-space shrink scripts.
- [`tests`](tests) — Linux KVM, Vulkan, Wayland compositor loopback, QMP `AF_UNIX`, Mach-O, `.icns`, and WebDAV test suite (`wsm_core_tests`).
- [`packaging`](packaging) — Automated upstream `reims-vgpu` + QEMU builder (`build-reims-linux.sh`, pinned to a tested reims-vgpu commit), AppImage bundler (`build-appimage.sh`), the release build run in CI (`ci/build-appimage-arch.sh`), and the `wsml-bin` AUR package (`aur/`).

---

## Building from Source

```bash
# 1. Build upstream reims-vgpu (Vulkan), custom QEMU (KVM + reims-graphics-pci + PipeWire), reims-ctl & reims-util
bash packaging/build-reims-linux.sh

# 2. Configure & build WSML C++20 libraries, daemon, CLI, GTK manager, and tests
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j

# 3. Run the Linux core & Wayland/Vulkan integration test suite
ctest --test-dir build --output-on-failure -V

# 4. Package the self-contained AppImage into dist/WSML-x86_64.AppImage
bash packaging/build-appimage.sh
```

---

## Acknowledgments

WSML builds on the original [WSM](https://github.com/mxhm11cr/WSM) architecture and upstream open-source work from [reims-vgpu](https://github.com/steelbrain/reims-vgpu), [QEMU](https://www.qemu.org/), [OpenCore](https://github.com/acidanthera/OpenCorePkg), and [EDK2](https://github.com/tianocore/edk2). macOS, Safari, Metal, and related marks are trademarks of Apple Inc.; Linux is a registered trademark of Linus Torvalds. WSML is an independent open-source project and is not affiliated with Apple Inc.
