# Master Plan: LSM Fork — Fedora 45 + KDE Wayland + Hybrid GPU + iOS Dev (Xcode & Simulator)

Master roadmap dari clean fork hingga **Runnable & Playable** untuk iOS development di mesin Fedora Linux 45 (KDE Plasma Wayland, Ryzen 5 5600H, 30 GiB RAM, NVMe ~194 GiB free, Hybrid AMD RADV + NVIDIA NVK).

> **Aturan Kerja**: Lihat [RULES.md](RULES.md) untuk standar micro-commit, branching, test-before-commit gate, maintenance plan, dan keamanan sudo.

---

## Dashboard Progress

| Phase | Fokus | Target Milestone | Status | Detail Micro-Phase |
|---|---|---|---|---|
| **Phase 0** | Git branch & DNF minimal | Siap build LSM | ✅ Done | [phase-0-1.md](phase-0-1.md) |
| **Phase 1** | Fix Fedora / KDE Wayland / Hybrid GPU probe + Build & Smoke | **M1: Build & Smoke OK** | ✅ Done | [phase-0-1.md](phase-0-1.md) |
| **Phase 2** | Runtime `reims-vgpu` + Custom QEMU + Hybrid GPU (`VK_INCOMPLETE` / RADV) | Runtime siap boot | ✅ Done | [phase-2.md](phase-2.md) |
| **Phase 3** | Fresh install & stabilisasi macOS Tahoe + Checkpoint Backup | **M2: Runnable** | ✅ Done | [phase-3.md](phase-3.md) |
| **Phase 4** | Porting WSM 0.2.6 (Xcode + iOS Simulator) & E2E Dev Test | **M3: Playable** | ✅ Done | [phase-4.md](phase-4.md) |
| **Phase 5** | NVK benchmark, USB iPhone passthrough, diagnostics, Fedora docs | Post-Playable Polish | ✅ Done (5.1, 5.3, 5.4 ✅; 5.2 host ready) | [phase-5.md](phase-5.md) |

---

## Baseline Hardware & Software

| Komponen | Spesifikasi Terverifikasi |
|---|---|
| OS / Kernel | Fedora Linux 45 (KDE Plasma Desktop), Kernel `7.2.11-300.fc45.x86_64`, SELinux `Enforcing` |
| DE / Display | KDE Plasma Wayland (KWin), `qdbus-qt6`, `wl-copy`/`wl-paste`, `pw-cat` |
| CPU / KVM | AMD Ryzen 5 5600H (6C/12T), `/dev/kvm` ready (`crw-rw-rw-`) |
| RAM / Storage | 30 GiB RAM (~23 GiB available), NVMe ~194 GiB free |
| GPU0 (Active) | AMD Radeon Graphics (`RADV RENOIR`), `1002:1638`, `card2` (`eDP-1`, `HDMI-A-1`) |
| GPU1 (dGPU) | NVIDIA RTX 3050 Laptop (`NVK GA107`), `10de:25a5`, `card1` (headless) |
| Toolchain | GCC `16.2.1`, CMake `4.3.0`, Qt `6.11.2`, Rust/Cargo `1.100.1`, Vulkan `1.4.363` / Mesa `26.2.3` |

---

## Definition of Done

- **M1 — Build & Smoke OK**: `lsm`, `lsmd`, `lsmlaunch`, `LsmManager` build bersih di Fedora 45, `ctest` 100% pass, `installer.sh --isolated dev-smoke --smoke` lulus, dan `LsmManager` render normal di KDE Wayland.
- **M2 — Runnable**: `reims-vgpu` + custom QEMU lulus `reims-ctl doctor` tanpa crash `VK_INCOMPLETE`; macOS Tahoe ter-install di instance terisolasi (`ios-dev`); boot/reboot, GPU, audio, clipboard 2 arah, WebDAV share, dan KDE Wayland Desktop ↔ Rootless Window switching jalan; checkpoint backup `qcow2` tersimpan.
- **M3 — Playable**: VM di **8 vCPU + 14–16 GiB RAM**, Xcode ter-install dengan first-launch & `_developer` group otomatis, iOS Simulator boot & jalan responsif dengan `lsm-sim-tune.sh` + `lsm-trim.sh`, siklus edit → build → run SwiftUI app di Simulator mulus.

---

## Risk Register

| Risiko | Dampak | Mitigasi |
|---|---|---|
| **Storage NVMe (~194 GiB free)** habis oleh macOS + Xcode + Simulator + cache build | Install gagal / host penuh | Gunakan 1 runtime Simulator dulu, bersihkan `target/` / `.xip` segera setelah selesai, pakai `lsm-shrink.sh`. |
| **Hybrid GPU `VK_INCOMPLETE` / NVK unstable** | QEMU exit sebelum macOS boot | Pasang `metal2vulkan-vk-incomplete.patch` dan default ke `MESA_VK_DEVICE_SELECT=1002:1638!` (RADV) dulu. |
| **Upstream `reims-vgpu` drift** dari commit base `43208fdfd` | Patch `lsm-120hz.patch` gagal apply | Audit commit terbaru di Phase 2.1; rebase atau pin commit secara eksplisit. |
| **GCC 16.2 / CMake 4.3 strictness** | Build C++ gagal | Verifikasi compile + `ctest` di Phase 1 sebelum masuk Phase 2. |
| **SELinux Enforcing** | `Permission denied` tak terduga pada runtime/USB | Diagnosa lewat `ausearch -m avc`; jangan matikan SELinux global. |
| **iOS Simulator CPU-heavy** (tanpa full Metal 3D) | Lag & CPU 100% | Wajib aktifkan `lsm-sim-tune.sh`, `lsm-trim.sh` (`diagnosticd`), dan alokasi 8 vCPU + 14–16 GiB RAM. |
