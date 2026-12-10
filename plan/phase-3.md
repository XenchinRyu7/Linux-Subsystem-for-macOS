# Phase 3 — First Boot & Stabilisasi macOS Tahoe (**Runnable**)

Prasyarat: **Phase 2** lulus.
Target Milestone: **M2 — Runnable** (VM macOS stabil untuk pemakaian harian di KDE Wayland + backup checkpoint sebelum Xcode).

---

### Micro-phase 3.1 — Siapkan Instance `lsm-default` (Pilihan User)
- [x] Cek ruang disk NVMe tersedia (`181 GiB` free sebelum download).
- [x] Gunakan instance default `~/.local/share/lsm` (`lsm-default`, port Manager `17421`, SSH `2222`, agent `4445`) sesuai pilihan user agar langsung terintegrasi dengan shortcut utama KDE tanpa `.env`.
- [x] Fix bug clean-install upstream: `missing_reims_runtime_assets()` tidak lagi mewajibkan `prebuilt/` sebelum `reims-ctl create` pertama (commit `66d43df`).

### Micro-phase 3.2 — Download Installer macOS Tahoe & Create VM
- [x] Mulai setup lewat `lsmd.service` (`saefulrdevs`, `en-US`, `ID`, keyboard `US`, timezone `Asia/Jakarta`).
- [x] Download `macOS-Tahoe-26.7.3-25G342-offline-installer.img` (19 GiB, ~29 menit, otomatis ter-cache di `~/.local/share/lsm/runtime/reims-ctl/installers/`).

### Micro-phase 3.3 — Headless Recovery → APFS → `startosinstall`
- [x] Custom QEMU + `reims-vgpu` + patched `metal2vulkan` sukses boot Recovery headless di AMD RADV (`MESA_VK_DEVICE_SELECT=1002:1638!`, `VK_LOADER_DEVICE_SELECT=0x1002:0x1638`) tanpa `VK_INCOMPLETE`.
- [x] Recovery Terminal otomatis, format APFS `Macintosh HD`, staging installer lolos CRC, dan `startosinstall` sukses menulis `disk.qcow2` (`37 GiB`).

### Micro-phase 3.4 — First Boot Setup Assistant → Offline Provisioning
- [x] Fix 2 bug upstream di `provisioner_linux.cpp` untuk Recovery boot pada Tahoe:
  - Aktifkan sementara OpenCore `ShowPicker=true, Timeout=0` + restore otomatis di jalur fresh-install (commit `704e44b`).
  - Naikkan threshold centroid picker `cx < 0.46` → `cx < 0.49` untuk 1080p OpenCanopy (`cx=0.4706`, commit `c5805a0`).
- [x] `lsm-offline-setup.sh` sukses memasang akun `saefulrdevs`, auto-login, `lsm-session-policy`, SSH key, `lsm-guest-agent`, dan auto-grant TCC `screen_recording=granted` (`phase=ready`, 67 apps ter-sync).

### Micro-phase 3.5 — Verifikasi Core Integration di Guest
- [x] Verifikasi di dalam macOS Tahoe 26.7.3 (`Build 25G342`):
  - GPU `AMD Radeon Graphics (RADV RENOIR)`, **`7.5 GB VRAM`**, **`Metal Support: Metal 3`** (`1920x1080`)
  - `lsm-guest-agent` terhubung (`agent_connected: true`, `screen_recording: granted`)
  - Audio PipeWire & SSH (`127.0.0.1:2222`) aktif, user sudah berhasil masuk desktop macOS di jendela `"Linux Subsystem for macOS"`.

### Micro-phase 3.6 — Verifikasi KDE Wayland & Tuning Resource VM
- [x] Fix bug focus-stealing tiap 30 detik di KDE Wayland (`lsmd_linux.cpp` periodic tick tidak lagi memanggil `desktop_window_set_visible(true)` / `workspace.activeWindow = w` saat di desktop mode).
- [x] Eject installer `.img` dari `vm.toml` (file tetap aman di cache) dan set resource optimal iOS dev:
  - **vCPU**: `8`
  - **RAM**: `16 GiB` (`16G`)
  - **Refresh rate**: `120 Hz` (dengan `lsm-120hz.patch`)

### Micro-phase 3.7 — Checkpoint Backup & Disk Hygiene
- [x] Matikan VM dengan bersih (`POST /api/vm/stop`).
- [x] Buat instant copy-on-write snapshot checkpoint sebelum Xcode:
  - `reims-ctl snapshot take lsm-default clean-macos-pre-xcode` (hanya **`7 MB`**, menyimpan `disk.qcow2` + `OVMF_VARS.fd` + `vm.toml`).
- [x] Sisa NVMe `/` saat ini **`125 GiB` free** (plus `243 GiB` unallocated tersedia di `nvme1n1` bila nanti ingin buat partisi `nvme1n1p3`).

**Exit Gate M2 (Runnable)**: ✅ TERCAPAI — macOS Tahoe 26.7.3 (`Metal 3`, `7.5 GB VRAM`) berjalan mulus di Fedora 45 KDE Wayland, resource 8 vCPU / 16 GiB RAM / 120 Hz terpasang, dan checkpoint snapshot `clean-macos-pre-xcode` tersimpan.
