# Fedora Linux + KDE Plasma Wayland + Hybrid GPU & iOS Development Guide

This guide documents the verified setup, tuning, and benchmark results for running **Linux Subsystem for macOS (LSM)** with **Xcode + iOS Simulator** on **Fedora Linux** (KDE Plasma Wayland, SELinux `Enforcing`, hybrid AMD + NVIDIA laptop).

---

## 1. Verified Baseline

| Component | Verified Version / Spec |
|---|---|
| OS / Kernel | Fedora Linux 45 (KDE Plasma Desktop Edition), Kernel `7.2.11-300.fc45.x86_64` |
| Security | SELinux `Enforcing` (no need to disable SELinux) |
| Session / DE | KDE Plasma Wayland (`KWin`), `qdbus-qt6`, `wl-copy`/`wl-paste`, `pw-cat` |
| CPU / KVM | AMD Ryzen 5 5600H (6C/12T), AMD-V enabled, `/dev/kvm` ready |
| Host RAM / Storage | 30 GiB RAM, NVMe SSD (recommended: 80+ GiB free for macOS + Xcode + 1 Simulator runtime) |
| Hybrid GPU | `GPU0`: AMD Radeon Graphics (`RADV RENOIR`, `1002:1638`, `eDP-1`) + `GPU1`: NVIDIA RTX 3050 Laptop (`NVK GA107`, `10de:25a5`, headless) — Mesa `26.2.8` |
| Guest OS & Dev Stack | macOS Tahoe `26.7.3` (`25G342`), **Xcode 26.4 Universal (`17E192`)**, **iOS 26.4 Universal Simulator (`23E244`)** |

---

## 2. Fedora Host Dependencies & One-Time Setup

### Build & Runtime Packages (`dnf`)
`./install.sh` automatically detects Fedora and installs required packages, including `qt6-qtwebengine-devel`, `qt6-qttools` (provides `qdbus-qt6`), `wl-clipboard`, and `7zip`:

```bash
sudo dnf install -y \
  cmake ninja-build gcc-c++ pkgconf-pkg-config git curl tar \
  qt6-qtbase-devel qt6-qtwebengine-devel qt6-qttools \
  libX11-devel libXext-devel libXfixes-devel \
  wayland-devel wl-clipboard pipewire-utils \
  rust cargo clang llvm-devel 7zip vulkan-tools
```

### One-Time Host Permissions (USB Passthrough + `vm.max_map_count` + `kvm` Group)
Run once on the Fedora host (keeps SELinux `Enforcing`):

```bash
sudo sh -c '
printf "# reims-ctl: USB devices for VMs (reims-ctl usb --help)\nSUBSYSTEM==\"usb\", ENV{DEVTYPE}==\"usb_device\", ATTR{bDeviceClass}!=\"09\", GROUP=\"kvm\", MODE=\"0664\", TAG+=\"uaccess\"\n" > /etc/udev/rules.d/70-reims-ctl-usb.rules
udevadm control --reload && udevadm trigger --subsystem-match=usb
echo "vm.max_map_count=4194304" > /etc/sysctl.d/99-reims-ctl.conf
sysctl -w vm.max_map_count=4194304
usermod -aG kvm "$SUDO_USER"
'
```

Log out and back in once so the `kvm` group membership takes effect.

---

## 3. KDE Plasma Wayland Notes

- **KWin D-Bus Tool**: Fedora packages Qt6's D-Bus CLI as `/usr/bin/qdbus-qt6` (not `qdbus6`). LSM automatically resolves `qdbus6` → `qdbus-qt6` → `qdbus`.
- **Daemon Session**: Run `lsmd` via `systemctl --user enable --now lsmd.service` so it inherits `WAYLAND_DISPLAY`, `DISPLAY`, and `DBUS_SESSION_BUS_ADDRESS`.
- **Desktop vs Window Mode**: In Desktop Mode, the periodic background tick does not re-activate the QEMU window in KWin, so typing in host Fedora apps will not lose focus.

---

## 4. Hybrid GPU (AMD RADV + NVIDIA NVK) & Benchmark

### Automatic Vulkan GPU Selection
On hybrid laptops where the built-in display (`eDP-1`) is wired to `amdgpu` (`RADV`) and the discrete GPU is headless `nouveau` (`NVK`), LSM automatically selects the active display GPU (`MESA_VK_DEVICE_SELECT=1002:1638!` + `VK_LOADER_DEVICE_SELECT=0x1002:0x1638`) and applies `packaging/linux/patches/metal2vulkan-vk-incomplete.patch` (fixes `VK_INCOMPLETE` enumeration failures on multi-GPU hosts).

You can override the Vulkan device at any time:

```bash
# Opt into NVIDIA RTX 3050 (NVK)
LSM_VULKAN_DEVICE=10de:25a5! lsm runtime start lsm-default

# Or set for the systemd user daemon
systemctl --user set-environment LSM_VULKAN_DEVICE=10de:25a5!
systemctl --user restart lsmd.service

# Restore automatic default (RADV)
systemctl --user unset-environment LSM_VULKAN_DEVICE
systemctl --user restart lsmd.service
```

### Verified A/B Benchmark (Fedora 45, Mesa 26.2.8, macOS Tahoe 26.7.3)
Both GPUs boot cleanly with **Metal 3** support and zero Vulkan crashes. Same native Swift Metal compute workload (`100 × 1M` floats, 32 FMA ops/element, `storageModeShared`):

| Metric | **AMD Radeon (`RADV RENOIR`, `1002:1638!`)** *(Default)* | **NVIDIA RTX 3050 (`NVK GA107`, `10de:25a5!`)** |
|---|---|---|
| Boot to SSH | `33s` | `26s` |
| Guest Metal & VRAM | **Metal 3 • 11 GB VRAM** | Metal 3 • 4 GB VRAM |
| **Metal Compute (`100 × 1M` FMA)** | **`0.084s` (`0.84 ms/iter`, `79.8 GFLOPS`) — 3.6× faster** | `0.301s` (`3.01 ms/iter`, `22.3 GFLOPS`) |
| dGPU RTD3 Power State | **`suspended / D3cold` (0 W)** | `active / D0` (returns to suspend on VM stop) |
| Host Thermals & Power | CPU `Tctl +63.6°C`, iGPU `+55.0°C`, **PPT `5.0 W`** | CPU `Tctl +73.9°C` (**+10.3°C**), `+66.0°C`, **PPT `27.0 W`** |

**Recommendation**: Keep **AMD RADV (`1002:1638!`)** as the permanent default on hybrid AMD + open-source `NVK` laptops. Unified memory avoids PCIe staging copies for Metal shared buffers and keeps the dGPU asleep in `D3cold`.

---

## 5. Xcode & iOS Simulator Workflow

### Recommended VM Allocation
```bash
lsm runtime set lsm-default --cpus 8 --memory 16G --refresh-rate 120
```

### Snapshot Before Major Changes
Taking a qcow2 snapshot while the VM is stopped is instant (~7 MB metadata):

```bash
lsm runtime snapshot take lsm-default clean-macos-pre-xcode
lsm runtime snapshot list lsm-default
# Rollback if needed:
# lsm runtime snapshot restore lsm-default clean-macos-pre-xcode
```

### Installing Xcode (x86_64 Universal Only!)
1. Download **`Xcode 26.x Universal.xip`** from `https://developer.apple.com/download/all/` — **do not** download the `Apple silicon`-only `.xip`, as the KVM guest is Intel `x86_64`.
2. Keep the `.xip` intact on Linux and install it inside macOS via `LsmManager` (`+ Install app`) or `lsm-install.sh`, which automatically:
   - Verifies `x86_64` architecture via `lipo`
   - Runs `xcode-select -s`, `xcodebuild -license accept`, `xcodebuild -runFirstLaunch`
   - Enables `DevToolsSecurity` and adds the macOS user to the `_developer` group
3. Download 1 iOS Simulator runtime inside macOS:
   ```bash
   xcodebuild -downloadPlatform iOS
   ```

### Tuning Guest & iOS Simulator Performance
- **macOS guest trim**: Run `lsm-trim.sh` once inside macOS (`134 jobs off`, disables Spotlight/Apple Intelligence/verbose `diagnosticd` logging).
- **iOS Simulator auto-tuning**: LSM automatically runs `lsm-sim-tune.sh` when `Simulator.app` opens (or trigger manually via `lsm sim-tune`). Disables device bezels (`ShowChrome=0`), Liquid Glass live blurs, and 15 Simulator background indexing/AI daemons:
  - Verified CPU impact on booted **iPhone 17 (iOS 26.4)**: guest CPU dropped from **70.8% busy → 10.1% busy (7× lighter)** and freed **~1.6 GiB RAM**.
- **Verified SwiftUI build speed** (Ryzen 5 5600H, 8 vCPU / 16 GiB):
  - Clean build (`x86_64-apple-ios18.0-simulator`, cold SDK cache): **65s**
  - Incremental rebuild: **4s**

---

## 6. Diagnostics & Physical iPhone USB Passthrough

### Diagnosing Apps That Fail to Open
Check why a macOS app didn't show a window (checks running state, `arm64`-only binary, `LSMinimumSystemVersion`, recent `.ips` crash reports, and code signature):

```bash
lsm app-check com.apple.dt.Xcode
lsm app-check /Applications/SomeApp.app
```

### USB Passthrough for Physical iPhone Testing
With `/etc/udev/rules.d/70-reims-ctl-usb.rules` and `kvm` group active:

```bash
# List host USB devices (no sudo needed)
lsm runtime usb

# Attach an iPhone to the VM (live or persistent)
lsm runtime usb lsm-default --add <NUMBER_OR_VID:PID>

# Return the device back to Fedora
lsm runtime usb lsm-default --remove <NUMBER_OR_VID:PID>
```
