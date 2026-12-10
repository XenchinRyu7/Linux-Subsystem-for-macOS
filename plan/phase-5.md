# Phase 5 — Tuning Lanjutan & Polish (Post-Playable)

Dilakukan setelah **M3 (Playable)** tercapai.

---

### Micro-phase 5.1 — Benchmark Hybrid GPU: RADV vs NVK
- [x] Uji override `LSM_VULKAN_DEVICE=10de:25a5!` (NVIDIA RTX 3050 Laptop via `NVK GA107`) vs baseline `1002:1638!` (`RADV RENOIR`) pada Fedora 45 / Mesa `26.2.8` (snapshot aman `xcode-26.4-ready` tersimpan sebelum uji).
- [x] Bandingkan stabilitas, Metal 3 compute (`100 × 1M` FMA), daya/suhu, dan RTD3:
  - **AMD RADV (`1002:1638!`, Default)**: boot `33s`, Metal 3, `11 GB VRAM`, **`0.084s` (`79.8 GFLOPS`, 3.6× lebih cepat)**, RTX 3050 tetap `D3cold` (0 W), CPU `Tctl +63.6°C`, PPT `5.0 W`.
  - **NVIDIA RTX 3050 NVK (`10de:25a5!`)**: boot `26s` (0 crash, patch `VK_INCOMPLETE` lulus), Metal 3, `4 GB VRAM`, `0.301s` (`22.3 GFLOPS`), RTD3 bangun `D0` dan kembali suspend saat VM stop, CPU `Tctl +73.9°C` (+10.3°C), PPT `27.0 W`.
- [x] Rekomendasi permanen: pertahankan **AMD RADV (`1002:1638!`)** sebagai default otomatis pada hybrid AMD + NVIDIA (`nouveau/NVK`), dengan `LSM_VULKAN_DEVICE=10de:25a5!` tersedia sebagai opt-in override.

### Micro-phase 5.2 — USB Passthrough iPhone Fisik ke Xcode
- [x] Verifikasi host USB passthrough di Fedora 45 (SELinux `Enforcing`): `/etc/udev/rules.d/70-reims-ctl-usb.rules`, grup `kvm`, ACL `uaccess` di `/dev/bus/usb`, dan `lsm runtime usb` berjalan normal tanpa `sudo` / AVC denial.
- [ ] Passthrough iPhone fisik via USB (`lsm runtime usb lsm-default --add <device>`) dan tes **Build & Run on Device** langsung dari Xcode *(opsional — siap dijalankan kapan saja saat iPhone fisik dicolokkan)*.

### Micro-phase 5.3 — Porting App Launch Diagnostics
- [x] Porting `reference/WSM/src/wsm-guest/agent/wsm-app-check.sh` → `src/lsm-guest/agent/lsm-app-check.sh` untuk diagnosa cepat app crash (`.ips`), binary `arm64`-only, `LSMinimumSystemVersion`, atau signature rusak.
- [x] Daftarkan ke `CMakeLists.txt` & `packaging/linux/build-user.sh`, serta tambahkan endpoint `POST /api/guest/app-check` dan CLI `lsm app-check <bundle_id|path>`.

### Micro-phase 5.4 — Dokumentasi & Clean Commits
- [x] Dokumentasikan setup Fedora 45 + KDE Plasma Wayland + Hybrid GPU (termasuk tabel benchmark RADV vs NVK) + Xcode/iOS Simulator + USB passthrough di `docs/FEDORA.md` (file terpisah agar bebas konflik saat rebase/merge dengan upstream `Long0823-1/Linux-Subsystem-for-macOS`).
- [x] Commit atomik per fitur (`feat(diagnostics)`, `docs(fedora)`, `docs(plan)`) dengan semua unit test lulus 12/12 dan push ke `origin/feat/fedora-wayland-ios-dev`.
