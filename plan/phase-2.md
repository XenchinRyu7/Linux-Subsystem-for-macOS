# Phase 2 — Runtime `reims-vgpu` + Custom QEMU + Hybrid GPU (RADV/NVK)

Prasyarat: **M1 (Phase 1)** lulus.
Tujuan: membangun runtime grafis + QEMU kustom yang stabil di Fedora 45 tanpa crash `VK_INCOMPLETE` pada laptop hybrid AMD + NVIDIA.

---

### Micro-phase 2.1 — Clone & Audit Upstream `steelbrain/reims-vgpu`
- [ ] Clone `https://github.com/steelbrain/reims-vgpu` ke `~/reims-vgpu` (atau lokasi `LSM_RUNTIME_SRC`).
- [ ] Inspeksi `scripts/install-ctl.sh`: cek apakah mendukung `dnf`/Fedora atau perlu adaptasi/install paket manual.
- [ ] Cek versi `metal2vulkan` di `Cargo.toml`/`Cargo.lock`: pastikan apakah fix `VK_INCOMPLETE` (WSM issue #161) sudah ada di upstream.
- [ ] Cek commit base terhadap `packaging/linux/patches/lsm-120hz.patch` dan `lsm-window-title.patch` (`git apply --check`).

### Micro-phase 2.2 — Build Dependencies QEMU/Rust di Fedora 45
- [ ] Cocokkan daftar paket build dari `reims-vgpu/scripts/install-ctl.sh` dengan repo Fedora 45 (estimasi: `meson`, `glib2-devel`, `pixman-devel`, `libslirp-devel`, `spice-server-devel`, `libcacard-devel`, `libusb1-devel`, `vulkan-headers`, dll.).
- [ ] Install paket build via `dnf` dan verifikasi semuanya terdeteksi oleh `pkg-config`/`meson`.

### Micro-phase 2.3 — Porting & Refresh Patches
- [ ] Refresh `lsm-120hz.patch` dan `lsm-window-title.patch` bila upstream `reims-vgpu` sudah bergerak dari base `43208fdfd`.
- [ ] Jika `metal2vulkan` upstream belum punya fix `VK_INCOMPLETE`:
  - Port `reference/WSM/packaging/patches/metal2vulkan-vk-incomplete.patch` + wiring Cargo `[patch]` ke `packaging/linux/patches/` dan `packaging/linux/install-lsm-runtime.sh`.
- [ ] Evaluasi & terapkan `reference/WSM/packaging/patches/qemu-usb-kbd-1ms.patch` (polling keyboard USB 8ms → 1ms) pada source QEMU jika build path QEMU-nya membangun dari source.

### Micro-phase 2.4 — Kontrol Pemilihan GPU Vulkan (`RADV` Default, `NVK` Opt-in)
- [ ] Tambah dukungan `LSM_VULKAN_DEVICE` / `MESA_VK_DEVICE_SELECT` di `src/lsm-runtime/src/provisioner_linux.cpp` & `src/lsm-runtime/src/lsmd_linux.cpp` saat menjalankan `reims-ctl` dan QEMU.
- [ ] Terapkan default aman pada sistem hybrid RADV + NVK: pilih **AMD RADV (`1002:1638!`)** secara default agar tidak memicu RTD3 wake/bug NVK, dengan override bebas untuk uji **NVK (`10de:25a5!`)**.
- [ ] Ganti hardcoded `ReimsGraphics-4da5fbb5f7090a4f.rom` di `lsmd_linux.cpp` menjadi discovery dinamis `ReimsGraphics-*.rom`.

### Micro-phase 2.5 — Compile `reims-ctl`, `reims-vgpu` & Custom QEMU
- [ ] Jalankan `packaging/linux/install-lsm-runtime.sh` ke `~/.local/share/lsm`.
- [ ] Pantau log build Rust & QEMU, catat waktu build dan pemakaian disk (bersihkan artefak sementara jika perlu).

### Micro-phase 2.6 — Verifikasi Runtime & Vulkan Init
- [ ] Jalankan `~/.local/share/lsm/cache/cargo/bin/reims-ctl doctor`.
- [ ] Jalankan `lsm runtime doctor`.
- [ ] Pastikan tidak ada error `VK_INCOMPLETE`, library `reims-vgpu` ter-load, dan QEMU binary (`qemu-system-x86_64`) executable dengan SELinux Enforcing.

**Exit Gate Phase 2**: `reims-ctl doctor` dan `lsm runtime doctor` 100% hijau di Fedora 45.
