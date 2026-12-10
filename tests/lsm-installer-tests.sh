#!/bin/sh
# install.sh: syntax, help, dry-run plan, terminal fallback reason.
set -eu
SCRIPT=${1:?usage: lsm-installer-tests.sh <install.sh>}
fail() { echo "FAIL: $*" >&2; exit 1; }
bash -n "$SCRIPT" || fail "bash -n"
out=$("$SCRIPT" --help)
echo "$out" | grep -q 'curl -fsSL https://raw.githubusercontent.com/Long0823-1/Linux-Subsystem-for-macOS/main/install.sh' \
  || fail "one-liner missing from --help"
out=$("$SCRIPT" --dry-run --no-gui --yes --prefix /tmp/lsm-test-prefix)
echo "$out" | grep -q 'Install dialog unavailable: --no-gui' || fail "fallback reason missing"
echo "$out" | grep -q 'dry-run' || fail "dry-run plan missing"
echo "$out" | grep -q '/tmp/lsm-test-prefix' || fail "prefix not honoured"
if "$SCRIPT" --bogus >/dev/null 2>&1; then fail "unknown option accepted"; fi

# Diverged managed source with local changes: installer must move it aside
# untouched to a timestamped backup and fetch the latest main, not fail
# with "Not possible to fast-forward" on every retry.
if command -v git >/dev/null 2>&1; then
  T=$(mktemp -d)
  trap 'rm -rf "$T"' EXIT
  mkdir -p "$T/bin" "$T/upstream/packaging/linux"
  # Stub pkg-config so the Qt6 dependency check passes without Qt dev files.
  printf '#!/bin/sh\nexit 0\n' > "$T/bin/pkg-config"
  chmod +x "$T/bin/pkg-config"
  # Stub the remaining dependency probes so the test never tries to
  # install packages on a machine without qemu-img/mtools/bsdtar.
  for c in qemu-img mcopy bsdtar; do
    printf '#!/bin/sh\nexit 0\n' > "$T/bin/$c"
    chmod +x "$T/bin/$c"
  done
  cat > "$T/upstream/packaging/linux/build-user.sh" <<'EOS'
#!/bin/sh
mkdir -p "$LSM_INSTALL_PREFIX/bin"
cat > "$LSM_INSTALL_PREFIX/bin/LsmManager" <<'EOF'
#!/bin/sh
printf '%s\n' "$*" > "$(dirname "$0")/../manager-args"
EOF
chmod +x "$LSM_INSTALL_PREFIX/bin/LsmManager"
EOS
  chmod +x "$T/upstream/packaging/linux/build-user.sh"
  echo v1 > "$T/upstream/version.txt"
  git -C "$T/upstream" init -q -b main
  git -C "$T/upstream" -c user.email=t@t -c user.name=t add -A
  git -C "$T/upstream" -c user.email=t@t -c user.name=t commit -qm v1
  git clone -q --depth 1 --branch main "$T/upstream" "$T/lsm-src"
  echo v2 > "$T/upstream/version.txt"
  git -C "$T/upstream" -c user.email=t@t -c user.name=t commit -qam v2
  # Local commit (diverges from upstream) plus an uncommitted change.
  echo local > "$T/lsm-src/local.txt"
  git -C "$T/lsm-src" -c user.email=t@t -c user.name=t add local.txt
  git -C "$T/lsm-src" -c user.email=t@t -c user.name=t commit -qm local
  echo dirty >> "$T/lsm-src/version.txt"
  out=$(PATH="$T/bin:$PATH" LSM_INSTALL_REPO="$T/upstream" \
    "$SCRIPT" --yes --no-gui --no-launch --prefix "$T/prefix" --src "$T/lsm-src") \
    || fail "diverged-source install failed: $out"
  echo "$out" | grep -q 'Moving it aside untouched to:' || fail "backup notice missing"
  echo "$out" | grep -q 'Previous source preserved at:' || fail "backup path missing"
  [ "$(cat "$T/lsm-src/version.txt")" = v2 ] || fail "source not updated to v2"
  [ -x "$T/prefix/bin/LsmManager" ] || fail "Manager not installed"
  set -- "$T"/lsm-src.backup-*
  [ -d "$1" ] || fail "backup directory missing"
  [ -f "$1/local.txt" ] || fail "local commit content lost from backup"
  grep -q dirty "$1/version.txt" || fail "uncommitted change lost from backup"
  # Re-running with a clean, current source updates in place (no new backup).
  out=$(PATH="$T/bin:$PATH" LSM_INSTALL_REPO="$T/upstream" \
    "$SCRIPT" --yes --no-gui --no-launch --prefix "$T/prefix" --src "$T/lsm-src") \
    || fail "clean re-run failed: $out"
  echo "$out" | grep -q 'Moving it aside' && fail "clean source was backed up unnecessarily"
  # First launch after reinstall: with an existing VM the Manager must
  # open normally, not on the setup wizard (settings were preserved;
  # the wizard makes it look reset). Without a VM it opens setup.
  mkdir -p "$T/home/.config/lsm" "$T/root/runtime/reims-ctl/vms/Tahoe"
  printf '%s\n' "$T/root" > "$T/home/.config/lsm/root.txt"
  : > "$T/root/runtime/reims-ctl/vms/Tahoe/disk.qcow2"
  rm -f "$T/prefix/manager-args"
  out=$(HOME="$T/home" XDG_CONFIG_HOME="$T/home/.config" DISPLAY=:0 PATH="$T/bin:$PATH" LSM_INSTALL_REPO="$T/upstream" \
    "$SCRIPT" --yes --no-gui --prefix "$T/prefix" --src "$T/lsm-src") \
    || fail "existing-VM reinstall failed: $out"
  i=0; while [ ! -f "$T/prefix/manager-args" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i+1)); done
  [ -f "$T/prefix/manager-args" ] || fail "Manager not launched (existing VM)"
  [ "$(cat "$T/prefix/manager-args")" = "" ] \
    || fail "existing VM launched into setup: $(cat "$T/prefix/manager-args")"
  rm "$T/root/runtime/reims-ctl/vms/Tahoe/disk.qcow2" "$T/prefix/manager-args"
  out=$(HOME="$T/home" XDG_CONFIG_HOME="$T/home/.config" DISPLAY=:0 PATH="$T/bin:$PATH" LSM_INSTALL_REPO="$T/upstream" \
    "$SCRIPT" --yes --no-gui --prefix "$T/prefix" --src "$T/lsm-src") \
    || fail "fresh reinstall failed: $out"
  i=0; while [ ! -f "$T/prefix/manager-args" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i+1)); done
  [ -f "$T/prefix/manager-args" ] || fail "Manager not launched (fresh)"
  [ "$(cat "$T/prefix/manager-args")" = "--setup" ] \
    || fail "fresh install did not launch setup: $(cat "$T/prefix/manager-args")"
  # Failure must show its reason, not only re-run guidance.
  if out=$(PATH="$T/bin:$PATH" LSM_INSTALL_REPO="$T/no-such-repo" \
    "$SCRIPT" --yes --no-gui --no-launch --prefix "$T/prefix" --src "$T/fresh-src" 2>&1); then
    fail "bad-repo install unexpectedly succeeded"
  fi
  echo "$out" | grep -q 'Failure reason:' || fail "failure reason missing: $out"
fi
echo "lsm-installer-tests: all checks passed"
