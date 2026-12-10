# Phase 2 — Runtime `reims-vgpu` + Custom QEMU + Hybrid GPU (RADV/NVK)

Prasyarat: **M1 (Phase 1)** lulus.
Tujuan: membangun runtime grafis + QEMU kustom yang stabil di Fedora 45 tanpa crash `VK_INCOMPLETE` pada laptop hybrid AMD + NVIDIA.

---

### Micro-phase 2.1 — Clone & Audit Upstream `steelbrain/reims-vgpu`
- [x] Clone `https://github.com/steelbrain/reims-vgpu` ke `~/reims-vgpu` (commit `073414274`, branch `master`).
- [x] Inspeksi `scripts/install-ctl.sh`: sudah memiliki `dnf_pkgs` resmi untuk Fedora; mendukung `REIMS_INSTALL_SKIP_HOST_CHECKS=1` untuk run non-interaktif.
- [x] Cek versi `metal2vulkan` di `Cargo.toml`/`Cargo.lock` (`rev = ee1007a53bdd90ee850fe26a3187deedd1584f52`): fix `VK_INCOMPLETE` (WSM issue #161) **belum ada** di upstream → wajib di-patch.
- [x] Cek commit base terhadap `packaging/linux/patches/lsm-120hz.patch` dan `lsm-window-title.patch`: keduanya apply bersih tanpa conflict.

### Micro-phase 2.2 — Build Dependencies QEMU/Rust di Fedora 45
- [x] Cocokkan 44 paket `dnf_pkgs` dari `reims-vgpu/scripts/install-ctl.sh` dengan mesin Fedora 45 (18 paket kurang).
- [x] Install seluruh paket build via `dnf` (`0 missing`) + pasang udev rule `/etc/udev/rules.d/70-reims-ctl-usb.rules`, `vm.max_map_count=4194304` (`/etc/sysctl.d/99-reims-ctl.conf`), dan tambah user ke grup `kvm`.

### Micro-phase 2.3 — Porting & Refresh Patches
- [x] Verifikasi `lsm-120hz.patch` dan `lsm-window-title.patch` apply bersih pada `073414274`.
- [x] Port `reference/WSM/packaging/patches/metal2vulkan-vk-incomplete.patch` → `packaging/linux/patches/metal2vulkan-vk-incomplete.patch` dan wire Cargo `[patch."https://github.com/steelbrain/metal2vulkan"]` secara otomatis & idempoten di `packaging/linux/install-lsm-runtime.sh`.
- [x] Port `reference/WSM/packaging/patches/qemu-usb-kbd-1ms.patch` → `packaging/linux/patches/qemu-usb-kbd-1ms.patch` dan terapkan otomatis pada submodule `vendor/qemu` di `install-lsm-runtime.sh` (plus non-interactive `REIMS_INSTALL_SKIP_HOST_CHECKS=1` guard).

### Micro-phase 2.4 — Kontrol Pemilihan GPU Vulkan (`RADV` Default, `NVK` Opt-in)
- [x] Tambah `resolve_vulkan_device_select()` & `apply_vulkan_device_env()` di `host_probe.hpp` / `host_probe_linux.cpp`, dan pasang pada `provisioner_linux.cpp` & `vm_manager_linux.cpp`.
- [x] Default aman pada hybrid `amdgpu` (RADV) + `nouveau` (NVK): otomatis memilih RADV aktif (`1002:1638!`) agar tidak jatuh ke NVK maupun kena cross-GPU PCIe frame copy; bisa di-override kapan saja lewat `LSM_VULKAN_DEVICE=10de:25a5!` atau `auto` atau `reims-ctl set <vm> --gpu <N>`.
- [x] Ganti hardcoded `ReimsGraphics-4da5fbb5f7090a4f.rom` di `lsmd_linux.cpp` menjadi discovery dinamis `ReimsGraphics-*.rom`, plus tambah unit test di `tests/lsm_linux_tests.cpp`.

### Micro-phase 2.5 — Compile `reims-ctl`, `reims-vgpu` & Custom QEMU
- [x] Jalankan `sh packaging/linux/install-lsm-runtime.sh` ke `~/.local/share/lsm` (selesai dalam **10m54s**, exit 0, QEMU `11.1.90`, `reims-ctl`, `reims-restore`, `reims-util 0.1.0`, Ambrosia `0.1.3`).
- [x] Catat pemakaian disk: `~/reims-vgpu` = `6.3 GiB`, `~/.local/share/lsm` = `3.9 GiB`, sisa NVMe = **`181 GiB`**.

### Micro-phase 2.6 — Verifikasi Runtime & Vulkan Init
- [x] `~/.local/share/lsm/cache/cargo/bin/reims-ctl doctor` — semua check `ok` (KVM, udmabuf, `vm.max_map_count=4194304`, `lru_gen min_ttl_ms=0`, PipeWire audio, 3 Vulkan devices tanpa `VK_INCOMPLETE`, 4 USB devices, desktop session, `reims-util`).
- [x] `~/.local/bin/lsm runtime doctor` — 100% `ok`.
- [x] `ctest --test-dir build-linux --output-on-failure` — **12/12 passed (100%)**.
- [x] `sh packaging/linux/installer.sh --isolated dev-smoke --smoke` — lulus tanpa warning missing runtime (symlink runtime terdeteksi bersih).

**Exit Gate Phase 2**: ✅ TERCAPAI — `reims-ctl doctor`, `lsm runtime doctor`, `ctest` 12/12, dan `--smoke` 100% hijau di Fedora 45.
