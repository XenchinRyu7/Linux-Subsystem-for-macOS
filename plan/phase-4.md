# Phase 4 — Xcode & iOS Simulator (**Playable**)

Prasyarat: **M2 (Phase 3)** lulus + backup checkpoint tersimpan.
Target Milestone: **M3 — Playable** (Xcode + iOS Simulator nyaman dipakai untuk siklus coding → build → run harian).

---

### Micro-phase 4.1 — Porting `lsm-sim-tune.sh` & Auto-Trigger Simulator
- [x] Porting `reference/WSM/src/wsm-guest/agent/wsm-sim-tune.sh` → `src/lsm-guest/agent/lsm-sim-tune.sh`:
  - `ShowChrome -bool false` (tanpa bezel device)
  - `ReduceMotionEnabled`, `ReduceTransparencyEnabled`, `EnhancedBackgroundContrastEnabled` (matikan Liquid Glass live blur)
  - Disable/bootout daemon background berat di tiap booted Simulator (`searchd`, `mediaanalysisd`, `photoanalysisd`, `suggestd`, `spotlightknowledged`, `intelligence*`, dll.)
- [x] Tambahkan trigger otomatis di `lsmd_linux.cpp` saat window `com.apple.iphonesimulator` muncul (dengan cooldown 20s & retry tiap 30s selama masih `(Booting)`).
- [x] Tambahkan perintah CLI manual `lsm sim-tune` (`POST /api/guest/sim-tune`) untuk memicu/mengecek status tuning Simulator kapan saja (plus fix `XDG_CONFIG_HOME` & Vulkan env di `lsm runtime`).

### Micro-phase 4.2 — Otomasi Xcode First-Launch & Fix `_developer` Group
- [x] Porting pre-launch check Xcode dari `reference/WSM/src/wsm-runtime/src/window_streamer.cpp` ke jalur launch app di `lsmd_linux.cpp`:
  - Saat meluncurkan `com.apple.dt.Xcode`, jalankan `xcodebuild -checkFirstLaunchStatus` dan bila belum beres jalankan `sudo -n xcodebuild -license accept && sudo -n xcodebuild -runFirstLaunch`.
- [x] Perbaiki bug di `src/lsm-guest/agent/lsm-install.sh` line 61: ganti hardcoded user `lsm` menjadi `"${USER:-$(id -un)}"` pada `sudo dseditgroup -o edit -a ... _developer` (plus fix redirect stdout icon watchdog dari WSM 0.2.6).

### Micro-phase 4.3 — Sync `lsm-trim.sh` & Packaging Guest Scripts
- [x] Bawa perbaikan dari `reference/WSM/src/wsm-guest/agent/wsm-trim.sh` ke `src/lsm-guest/agent/lsm-trim.sh`:
  - `sudo log config --mode "level:default"` (hemat ~10% core dari `diagnosticd` saat Simulator aktif)
  - `NSUserKeyEquivalents` untuk `"Enter Full Screen"` / `"Exit Full Screen"` (`@^f`).
- [x] Daftarkan `lsm-sim-tune.sh`, `lsm-trim.sh`, `lsm-install.sh`, `lsm-shrink.sh` di `CMakeLists.txt` dan `packaging/linux/build-user.sh` agar ikut ter-install ke `$PREFIX/share/lsm/guest/`.
- [x] Rebuild & reinstall LSM, jalankan `ctest` (12/12 pass).

### Micro-phase 4.4 — Guest Trim & Install Xcode
- [x] Jalankan `lsm-trim.sh` di dalam macOS guest (`trim: v10 applied`, `134 jobs off, 101 disabled in the session`; VM dikonfigurasi 8 vCPU, 16 GiB RAM, 120 Hz, AMD RADV `11 GB VRAM`, Metal 3).
- [x] Install **Xcode 26.4 Universal (`Build 17E192`)** dari `Xcode_26.4_Universal.xip` via `lsm-install.sh` (`xcode-select`, `-license accept`, `-runFirstLaunch` → `FIRST_LAUNCH_OK`, `saefulrdevs` masuk grup `_developer`, sync ke `LsmManager`).
- [x] Salinan `.xip` di dalam guest otomatis terhapus oleh `lsm-install.sh`; salinan `~/Downloads/Xcode_26.4_Universal.xip` (2.8 GB) disimpan sebagai backup sesuai pilihan user (disk guest masih 72 GiB free / 15%, host `/` masih 84 GiB free / 62%).

### Micro-phase 4.5 — Install & Boot 1 Runtime iOS Simulator
- [x] Download **1 versi** iOS Simulator runtime: **iOS 26.4 Universal Simulator (`23E244`, 10.6 GB)** via `xcodebuild -downloadPlatform iOS`.
- [x] Boot 1 device **iPhone 17 (`E8C5F5BF-3B55-4064-8F9F-A6A6DE1D0369`)** di Simulator (first-boot + data migration: 381s; `Simulator.app` GUI berjalan).
- [x] Verifikasi `lsm-sim-tune.sh` men-tune device (`TUNED E8C5F5BF-3B55-4064-8F9F-A6A6DE1D0369`), `ShowChrome=0` (tanpa bezel), dan cek beban CPU guest sebelum vs sesudah tune:
  - Sebelum tune: `36.61% user, 34.15% sys, 29.23% idle` (~70.8% busy), `227M unused`
  - Sesudah tune: `3.35% user, 6.71% sys, 89.92% idle` (~10.1% busy — **7× lebih ringan**), `1878M unused` (+1.6 GiB RAM lega)
  - Sekaligus memperbaiki bug timeout 5 detik di `lsm sim-tune` CLI (`http_request(..., 300)` di `lsm_cli_linux.cpp`).

### Micro-phase 4.6 — End-to-End "Playable" Dev Test
- [x] Buat sample project **SwiftUI iOS App** (`~/Desktop/LSMDemoApp/LSMDemoApp.xcodeproj`, bundle ID `dev.saefulrdevs.LSMDemoApp`).
- [x] Build & Run ke **iPhone 17 (iOS 26.4 Simulator)** dan verifikasi visual UI lewat screenshot (`xcrun simctl io booted screenshot`).
- [x] Cek metrik & stabilitas:
  - Clean build (cold first SwiftUI SDK cache): **65 detik**
  - Incremental rebuild (`touch ContentView.swift`): **4 detik**
  - Aplikasi berjalan live (`UIKitApplication:dev.saefulrdevs.LSMDemoApp`, PID `4403`), SwiftUI UI + Dynamic Island + gradient & list ter-render bersih dengan Metal 3 (`62.3%` guest CPU idle)
  - Sesi VM berjalan stabil **80+ menit nonstop** (install Xcode + download 10.6 GB runtime + boot Simulator + build & run app) tanpa crash QEMU/Vulkan atau OOM di host Fedora (`84 GiB` host free, `72 GiB` guest free).
  - *(Catatan: `~/Desktop/LSMDemoApp/LSMDemoApp.xcodeproj` & `Simulator.app` dibiarkan siap di desktop macOS untuk eksplorasi langsung editor Xcode dan perbandingan Desktop vs Rootless Window Mode oleh user.)*

**Exit Gate M3 (Playable)**: ✅ TERCAPAI — Xcode 26.4 + iOS 26.4 Simulator jalan stabil, incremental rebuild 4 detik, CPU turun 7× dengan `lsm-sim-tune.sh`, dan disk/RAM aman.
