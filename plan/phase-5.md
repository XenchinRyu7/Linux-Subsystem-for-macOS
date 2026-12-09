# Phase 5 — Tuning Lanjutan & Polish (Post-Playable)

Dilakukan setelah **M3 (Playable)** tercapai.

---

### Micro-phase 5.1 — Benchmark Hybrid GPU: RADV vs NVK
- [ ] Uji override `LSM_VULKAN_DEVICE=10de:25a5!` (NVIDIA RTX 3050 Laptop via `NVK GA107`) vs baseline `1002:1638!` (`RADV RENOIR`).
- [ ] Bandingkan stabilitas (tidak crash/hang), Metal compute, FPS UI macOS, konsumsi daya/suhu laptop, dan perilaku wake RTD3.
- [ ] Tentukan rekomendasi permanen untuk konfigurasi hybrid AMD + NVIDIA.

### Micro-phase 5.2 — USB Passthrough iPhone Fisik ke Xcode
- [ ] Uji `lsm usb` + `lsm usb grant-permission` (udev rules + SELinux check di Fedora 45).
- [ ] Passthrough iPhone fisik via USB ke macOS guest dan tes **Build & Run on Device** langsung dari Xcode.

### Micro-phase 5.3 — Porting App Launch Diagnostics
- [ ] Porting `reference/WSM/src/wsm-guest/agent/wsm-app-check.sh` → `src/lsm-guest/agent/lsm-app-check.sh` untuk diagnosa cepat app crash (`.ips`), binary `arm64`-only, atau `LSMinimumSystemVersion`.

### Micro-phase 5.4 — Dokumentasi & Clean Commits
- [ ] Dokumentasikan setup Fedora 45 + KDE Plasma Wayland + Hybrid GPU + Xcode/iOS Simulator di `docs/LINUX.md` (atau `docs/FEDORA.md`).
- [ ] Rapikan history commit di branch kerja agar mudah di-maintain terhadap update upstream `Long0823-1/Linux-Subsystem-for-macOS`.
