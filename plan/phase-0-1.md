# Phase 0 & Phase 1 — Fondasi Fedora 45, KDE Wayland, Hybrid GPU Probe & Smoke Test

Target Milestone: **M1 — Build & Smoke OK**

---

## Phase 0 — Git Branch & Dependency Minimal

### Micro-phase 0.1 — Branch Kerja & Repo Hygiene
- [x] Buat branch kerja baru `feat/fedora-wayland-ios-dev` dari `main`.
- [x] Pastikan `reference/WSM` tetap ter-exclude di `.git/info/exclude` dan tidak pernah masuk `git status`.

### Micro-phase 0.2 — Install Paket DNF Minimal (User Execute)
Paket sudah dicek tersedia di repo Fedora 45:
```sh
sudo dnf install -y \
  qt6-qtwebengine-devel ninja-build qemu-img bsdtar \
  spice-server libslirp libcacard
```
- [x] Verifikasi setelah install:
  - `pkg-config --modversion Qt6WebEngineWidgets` (`6.11.2`)
  - `command -v ninja qemu-img bsdtar` (semua terpasang)

---

## Phase 1 — Fix Fondasi Fedora 45 + KDE Wayland + Hybrid GPU Probe

### Micro-phase 1.1 — Fix KDE Plasma Wayland (`qdbus-qt6`)
- [x] `src/lsm-runtime/src/lsmd_linux.cpp`: ubah pencarian `qdbus` di `desktop_window_set_visible()` menjadi `qdbus6` → `qdbus-qt6` → `qdbus`.
- [x] `src/lsm-services/src/services_linux.cpp`: ubah Klipper clipboard fallback di `read_host()` & `write_host()` agar juga memakai `qdbus-qt6` bila `qdbus6` tidak ada.

### Micro-phase 1.2 — Fix Deteksi Qt6 & Paket DNF di Installer/Build
- [x] `install.sh`:
  - Perbaiki `missing_deps()` agar mensyaratkan **kedua** header (`QtWidgets` + `QtWebEngineWidgets`) atau `pkg-config --exists Qt6Widgets Qt6WebEngineWidgets`.
  - Lengkapi `dep_install_command()` cabang `dnf` dengan `wl-clipboard`, `qt6-qttools`, `7zip`.
- [x] `src/lsm-manager-app/CMakeLists.txt` & `packaging/linux/build-user.sh`: tambahkan instruksi paket Fedora (`qt6-qtbase-devel qt6-qtwebengine-devel`) di pesan error Qt6 missing.

### Micro-phase 1.3 — Fix Hybrid GPU Probe (`host_probe_linux.cpp`)
- [x] `src/lsm-core/src/host_probe_linux.cpp`:
  - Sort daftar `/sys/class/drm/card*` secara deterministik (bukan urutan filesystem acak).
  - Pilih GPU prioritas dengan urutan: (1) GPU dengan konektor display aktif (`status == connected`), atau fallback (2) GPU hardware pertama yang valid.
  - Perbaiki deteksi `is_discrete`: jangan melabeli AMD APU/iGPU secara keliru sebagai discrete jika terdeteksi sebagai display internal atau saat ada dGPU terpisah; cek juga apakah Vulkan ICD tersedia.
- [ ] Tambahkan / verifikasi unit test di `tests/lsm_linux_tests.cpp` untuk memastikan `probe_host_system()` & `probe_primary_gpu()` jalan bersih di host hybrid GPU.

### Micro-phase 1.4 — Build CMake/Ninja & Unit Tests (`ctest`)
- [x] Compile CLI + libs + tests dulu (GCC 16.2 / CMake 4.3 lolos 0 error, `ctest` 12/12 pass, `lsm doctor` melaporkan `amdgpu 1002:1638`, `is_discrete: false`, `vulkan_supported: true`).
- [x] Setelah paket DNF (0.2) terpasang, build penuh termasuk `LsmManager`:
  ```sh
  cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=Release -DLSM_REQUIRE_MANAGER=ON
  cmake --build build-linux
  ```
- [x] Jalankan seluruh test suite:
  ```sh
  ctest --test-dir build-linux --output-on-failure
  ```
  *(12/12 passed, 100%)*

### Micro-phase 1.5 — Smoke Test Terisolasi & Verifikasi Visual KDE Wayland
- [x] Jalankan smoke test (tanpa install macOS):
  ```sh
  sh packaging/linux/installer.sh --isolated dev-smoke --smoke
  ```
  *(Daemon `lsmd` ok, Setup page HTTP 200, `LsmManager --smoke` ok, invalid-settings rejection ok)*
- [x] Verifikasi `source ~/lsm-dev-smoke.env && lsm doctor` melaporkan KVM OK + GPU primary benar (`amdgpu 1002:1638`) + Vulkan OK + `storage_free_gb: 193`.
- [ ] *(Opsional manual oleh user)* Buka `~/.local/bin/lsm-dev-smoke` secara visual di KDE Plasma Wayland untuk cek tampilan & native folder dialog KDE.

**Exit Gate M1**: ✅ TERCAPAI — `build-linux` hijau (termasuk `LsmManager`), `ctest` 12/12 pass, `--isolated dev-smoke --smoke` OK.
