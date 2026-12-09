# Phase 3 — First Boot & Stabilisasi macOS Tahoe (**Runnable**)

Prasyarat: **Phase 2** lulus.
Target Milestone: **M2 — Runnable** (VM macOS stabil untuk pemakaian harian di KDE Wayland + backup checkpoint sebelum Xcode).

---

### Micro-phase 3.1 — Siapkan Instance Terisolasi `ios-dev`
- [ ] Cek ruang disk NVMe tersedia (`df -h ~`), pastikan cukup minimal ~150+ GiB.
- [ ] Buat instance terisolasi:
  ```sh
  sh packaging/linux/installer.sh --isolated ios-dev
  ```
- [ ] Pastikan symlink ke runtime `~/.local/share/lsm/runtime/reims-ctl/{qemu,prebuilt,installers,ambrosia}` terpasang dengan benar.

### Micro-phase 3.2 — Download Installer macOS Tahoe & Create VM
- [ ] Mulai setup lewat `LsmManager` (`~/.local/bin/lsm-ios-dev`) atau CLI `lsm setup`.
- [ ] Pantau progress download & pembuatan VM via:
  ```sh
  source ~/lsm-ios-dev.env && lsm setup-progress --watch
  ```

### Micro-phase 3.3 — Headless Recovery → APFS → `startosinstall`
- [ ] Pantau `logs/provisioner.log` selama boot Recovery, format APFS `Macintosh HD`, staging installer, dan `startosinstall`.
- [ ] Jika stuck di tahap Recovery/picker, inspeksi QMP `screendump` dan perbaiki bila ada regresi.

### Micro-phase 3.4 — First Boot Setup Assistant → Offline Provisioning
- [ ] Pastikan transisi ke Setup Assistant terdeteksi dan offline provisioning (`lsm-offline-setup.sh`) berhasil memasang akun user, auto-login, `lsm-session-policy`, dan grant TCC Screen Recording untuk `lsm-guest-agent`.

### Micro-phase 3.5 — Verifikasi Core Integration di Guest
- [ ] Boot ke desktop macOS, cek `lsm status` (guest agent connected, versi agent terbaca).
- [ ] Verifikasi:
  - GPU (`reims-vgpu`) aktif & Metal compute jalan
  - Audio output (`pw-cat` → PipeWire Fedora)
  - Clipboard 2 arah (`wl-copy`/`wl-paste` ↔ `pbcopy`/`pbpaste`)
  - WebDAV home share (`~/Linux/home`) bisa dibaca/tulis dari macOS

### Micro-phase 3.6 — Verifikasi KDE Wayland & Tuning Resource VM
- [ ] Uji **Desktop ↔ Rootless Window switching** di KDE Plasma Wayland (pastikan KWin script via `qdbus-qt6` berhasil hide/show window `"Linux Subsystem for macOS"`).
- [ ] Uji input keyboard/mouse, HiDPI/fractional scaling Wayland, dan stabilitas 1x reboot penuh.
- [ ] Set resource VM untuk workload iOS dev:
  - **vCPU**: `8`
  - **RAM**: `14336` atau `16384` MiB
  - **Refresh rate**: uji `60` vs `120` Hz (`lsm runtime set lsm-ios-dev --refresh-rate 120`)

### Micro-phase 3.7 — Checkpoint Backup & Disk Hygiene
- [ ] Matikan VM dengan bersih (`lsm stop`).
- [ ] Simpan salinan backup bersih `disk.qcow2` + `OVMF_VARS.fd` (atau snapshot QMP) **sebelum** meng-install Xcode.
- [ ] Hapus file installer macOS sementara yang sudah tidak diperlukan bila NVMe perlu ruang ekstra.

**Exit Gate M2 (Runnable)**: macOS Tahoe boot konsisten, semua integrasi KDE Wayland berjalan, resource 8 vCPU / 14–16 GiB RAM stabil, dan backup bersih sudah tersimpan.
