# Aturan Kerja Engineering (Project Rules)

Aturan ini berlaku untuk seluruh pengerjaan fork LSM (Fedora 45 + KDE Plasma Wayland + Hybrid GPU + Xcode/iOS Simulator) supaya pengembangan tetap rapi, terukur, aman, dan bukan *vibe coding*.

---

## 1. Alur Kerja Micro-Phase (No Vibe Coding)
1. **Plan-first**: Setiap perubahan kode harus mengacu ke micro-phase yang tercatat di [plan.md](plan.md) dan file `plan/phase-*.md`. Jika muncul kebutuhan baru di tengah jalan, catat dulu di plan sebelum eksekusi.
2. **Satu perubahan logis, satu langkah**: Jangan campur beberapa fitur/refactor berbeda dalam satu batch perubahan tanpa verifikasi di tengahnya.
3. **Verifikasi objektif sebelum lanjut**: Jangan pernah menganggap perubahan "seharusnya jalan" tanpa bukti (hasil build, `ctest`, `--smoke`, log runtime, atau output command nyata).

---

## 2. Aturan Branch & Micro-Commit
1. **Jaga `main` tetap bersih**: Branch `main` dipakai untuk melacak upstream. Semua pekerjaan dilakukan di branch fitur (mis. `feat/fedora-wayland-ios-dev` atau sub-branch per-phase/fitur bila paralel).
2. **Atomic Micro-Commits**:
   - Pecah commit berdasarkan ruang lingkup logis (bukan satu commit raksasa berisi segalanya).
   - Format pesan commit (Conventional Commits):
     - `feat(<scope>): ...` — fitur baru (mis. `feat(gpu): ...`, `feat(ios): ...`)
     - `fix(<scope>): ...` — perbaikan bug (mis. `fix(wayland): ...`, `fix(fedora): ...`)
     - `chore(<scope>): ...` / `docs(plan): ...` — dokumentasi, plan, maintenance
     - `test(<scope>): ...` — penambahan atau perbaikan test
   - Contoh pemecahan commit yang benar:
     - Commit 1: `docs(plan): add micro-phase roadmap and engineering rules`
     - Commit 2: `fix(wayland): support qdbus-qt6 on Fedora KDE Plasma`
     - Commit 3: `fix(fedora): check Qt6WebEngineWidgets and complete dnf deps`
     - Commit 4: `fix(gpu): prioritize active display card in hybrid GPU probe`
3. **Gate "No Red Commits"**:
   - Setiap commit kode **wajib** lulus build (`cmake --build build-linux`) dan seluruh unit test (`ctest --test-dir build-linux --output-on-failure`).
   - Untuk perubahan runtime/installer, jalankan juga smoke test terkait (`--isolated ... --smoke` atau script test spesifik).
4. **Cek kebersihan sebelum commit**:
   - Selalu cek `git status` dan `git diff --cached`.
   - **Dilarang keras** meng-commit: `reference/`, file `.qcow2`/`.iso`/`.dmg`/`.xip`, `build-linux/`, kredensial/SSH key/password, atau file sementara.
5. **Aturan Push**:
   - Push dilakukan setelah serangkaian micro-commit lulus verifikasi/gate.
   - Pastikan remote tujuan adalah fork pribadi (bukan upstream), dan **jangan pernah force-push ke `main`**.

---

## 3. Maintenance Plan (Single Source of Truth)
- Setiap kali 1 micro-phase selesai dan terverifikasi:
  1. Centang checkbox (`[x]`) di `plan/phase-*.md` terkait.
  2. Update tabel Dashboard Progress di [plan.md](plan.md) saat status phase berubah.
  3. Catat temuan/kendala penting atau keputusan teknis baru di file phase atau Risk Register agar konteks selalu terjaga antar sesi.

---

## 4. Keamanan, Sudo & Unattended Workflow
1. **Jangan pernah kirim password `sudo`, password macOS, atau token di chat/git.**
2. Semua build (CMake, Ninja, Rust/Cargo, QEMU user-space) dan instance terisolasi (`~/.local/share/lsm-*`) berjalan di **user-space tanpa `sudo`**.
3. Kebutuhan `sudo dnf install` dikelompokkan sekali di awal phase (batch), sehingga proses build/compile/test yang panjang bisa ditinggal jalan otomatis tanpa interupsi `sudo`.
4. **SELinux tetap `Enforcing`**: jika terjadi penolakan akses, diagnosa dan perbaiki konteks/aturan secara spesifik, bukan mematikan SELinux secara global.

---

## 5. Lisensi & Referensi Upstream
- `reference/WSM` (Apache-2.0) dan `steelbrain/reims-vgpu` / QEMU (GPL untuk patch QEMU) tetap menghormati lisensi masing-masing.
- Setiap patch yang di-port dari `reference/WSM` harus menyertakan keterangan asal patch/issue di header patch atau pesan commit.
