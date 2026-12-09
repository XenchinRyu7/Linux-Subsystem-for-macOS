# Phase 4 — Xcode & iOS Simulator (**Playable**)

Prasyarat: **M2 (Phase 3)** lulus + backup checkpoint tersimpan.
Target Milestone: **M3 — Playable** (Xcode + iOS Simulator nyaman dipakai untuk siklus coding → build → run harian).

---

### Micro-phase 4.1 — Porting `lsm-sim-tune.sh` & Auto-Trigger Simulator
- [ ] Porting `reference/WSM/src/wsm-guest/agent/wsm-sim-tune.sh` → `src/lsm-guest/agent/lsm-sim-tune.sh`:
  - `ShowChrome -bool false` (tanpa bezel device)
  - `ReduceMotionEnabled`, `ReduceTransparencyEnabled`, `EnhancedBackgroundContrastEnabled` (matikan Liquid Glass live blur)
  - Disable/bootout daemon background berat di tiap booted Simulator (`searchd`, `mediaanalysisd`, `photoanalysisd`, `suggestd`, `spotlightknowledged`, `intelligence*`, dll.)
- [ ] Tambahkan trigger otomatis di `lsmd_linux.cpp` saat window `com.apple.iphonesimulator` muncul (dengan cooldown 20s & retry tiap 30s selama masih `(Booting)`).
- [ ] Tambahkan perintah CLI manual `lsm sim-tune` untuk memicu/mengecek status tuning Simulator kapan saja.

### Micro-phase 4.2 — Otomasi Xcode First-Launch & Fix `_developer` Group
- [ ] Porting pre-launch check Xcode dari `reference/WSM/src/wsm-runtime/src/window_streamer.cpp` ke jalur launch app di `lsmd_linux.cpp`:
  - Saat meluncurkan `com.apple.dt.Xcode`, jalankan `xcodebuild -checkFirstLaunchStatus` dan bila belum beres jalankan `sudo -n xcodebuild -license accept && sudo -n xcodebuild -runFirstLaunch`.
- [ ] Perbaiki bug di `src/lsm-guest/agent/lsm-install.sh` line 61: ganti hardcoded user `lsm` menjadi `"$USER"` pada `sudo dseditgroup -o edit -a "$USER" -t user _developer`.

### Micro-phase 4.3 — Sync `lsm-trim.sh` & Packaging Guest Scripts
- [ ] Bawa perbaikan dari `reference/WSM/src/wsm-guest/agent/wsm-trim.sh` ke `src/lsm-guest/agent/lsm-trim.sh`:
  - `sudo log config --mode "level:default"` (hemat ~10% core dari `diagnosticd` saat Simulator aktif)
  - `NSUserKeyEquivalents` untuk `"Enter Full Screen"` / `"Exit Full Screen"` (`@^f`).
- [ ] Daftarkan `lsm-sim-tune.sh`, `lsm-trim.sh`, `lsm-install.sh`, `lsm-shrink.sh` di `CMakeLists.txt` dan `packaging/linux/build-user.sh` agar ikut ter-install ke `$PREFIX/share/lsm/guest/`.
- [ ] Rebuild & reinstall LSM, jalankan `ctest`.

### Micro-phase 4.4 — Guest Trim & Install Xcode
- [ ] Jalankan `lsm-trim.sh` di dalam macOS guest.
- [ ] Install **Xcode** (disarankan download `.xip` dari Apple Developer atau App Store; pantau ruang disk NVMe ~194 GiB).
- [ ] Setelah ekstraksi & first-launch selesai, langsung hapus file `.xip` dan jalankan `lsm-shrink.sh` bila ruang disk perlu direklamasi.

### Micro-phase 4.5 — Install & Boot 1 Runtime iOS Simulator
- [ ] Download **1 versi** iOS Simulator runtime saja dulu (hemat ~8–10 GB).
- [ ] Boot 1 device iPhone di Simulator.
- [ ] Verifikasi `lsm-sim-tune.sh` men-tune device (`TUNED <udid>`), tanpa bezel, dan cek beban CPU host & guest sebelum vs sesudah tune.

### Micro-phase 4.6 — End-to-End "Playable" Dev Test
- [ ] Buka Xcode → buat sample project **SwiftUI iOS App**.
- [ ] Build & Run (`Cmd + R`) ke iOS Simulator.
- [ ] Cek:
  - Waktu clean build & incremental rebuild
  - Responsivitas editor Xcode (scroll, typing, autocomplete, shortcut)
  - Responsivitas iOS Simulator (tap, scroll list, navigasi, keyboard input)
  - Perbandingan kenyamanan kerja antara mode **Desktop** vs **Rootless Window** di KDE Plasma Wayland
  - Stabilitas sesi kerja 30+ menit tanpa crash QEMU/Vulkan atau OOM di host Fedora.

**Exit Gate M3 (Playable)**: Xcode + iOS Simulator jalan stabil, responsif untuk dev harian, dan disk/RAM tetap dalam batas aman.
