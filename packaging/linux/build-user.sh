#!/bin/sh
# Build + install Linux Subsystem for macOS for the current user. Uses CMake when available and a
# direct g++ build otherwise (Arch minimal installs may lack cmake/ninja).
# The Qt6 Manager (LsmManager) is required by default: if Qt6 is missing
# (CMake path) or cmake is absent (g++ fallback cannot build the Manager),
# this script fails loudly instead of silently installing without it.
# Set LSM_ALLOW_NO_MANAGER=1 for an explicit CLI-only install.
set -eu
SRC_DIR=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
PREFIX=${LSM_INSTALL_PREFIX:-"$HOME/.local"}
BUILD_DIR=${1:-"$SRC_DIR/build-linux"}
# Reinstall/update must not reset user settings. Snapshot them first and
# verify/restore after program files are replaced; reset only on request.
. "$SRC_DIR/packaging/linux/preserve-settings.sh"
lsm_preserve_begin
if [ "${LSM_RESET_SETTINGS:-0}" = 1 ]; then lsm_reset_settings; fi
mkdir -p "$BUILD_DIR/bin" "$PREFIX/bin" "$PREFIX/share/lsm/manager" "$PREFIX/share/lsm/guest" "$PREFIX/share/lsm/guest-agent"

if command -v cmake >/dev/null 2>&1; then
  if command -v ninja >/dev/null 2>&1; then GEN="-G Ninja"; else GEN=""; fi
  if [ "${LSM_ALLOW_NO_MANAGER:-0}" = 1 ]; then REQUIRE_MANAGER=OFF; else REQUIRE_MANAGER=ON; fi
  # shellcheck disable=SC2086
  cmake -S "$SRC_DIR" -B "$BUILD_DIR" $GEN -DCMAKE_BUILD_TYPE=Release \
    -DLSM_REQUIRE_MANAGER=$REQUIRE_MANAGER
  cmake --build "$BUILD_DIR" -j"$(nproc 2>/dev/null || echo 4)"
  cmake --install "$BUILD_DIR" --prefix "$PREFIX"
else
  CXX=${CXX:-g++}
  COMMON="-std=c++20 -O2 -Wall -Wextra -Wno-unused-parameter -pthread \
    -I$SRC_DIR/src/lsm-proto/include -I$SRC_DIR/src/lsm-core/include \
    -I$SRC_DIR/src/lsm-compositor/include -I$SRC_DIR/src/lsm-services/include \
    -I$SRC_DIR/src/lsm-runtime/include"
  LIB_SOURCES="$SRC_DIR/src/lsm-core/src/host_probe_linux.cpp \
    $SRC_DIR/src/lsm-core/src/vm_manager_linux.cpp \
    $SRC_DIR/src/lsm-core/src/qmp_unix_linux.cpp \
    $SRC_DIR/src/lsm-compositor/src/compositor_linux.cpp \
    $SRC_DIR/src/lsm-services/src/services_linux.cpp \
    $SRC_DIR/src/lsm-runtime/src/app_registry.cpp \
    $SRC_DIR/src/lsm-runtime/src/guest_bridge_linux.cpp \
    $SRC_DIR/src/lsm-runtime/src/shell_integration_linux.cpp \
    $SRC_DIR/src/lsm-runtime/src/provisioner_linux.cpp \
    $SRC_DIR/src/lsm-runtime/src/fresh_install_linux.cpp \
    $SRC_DIR/src/lsm-runtime/src/setup_assistant.cpp \
    $SRC_DIR/src/lsm-runtime/src/setup_options_linux.cpp \
    $SRC_DIR/src/lsm-runtime/src/smbios.cpp \
    $SRC_DIR/src/lsm-runtime/src/tcc_grant_linux.cpp \
    $SRC_DIR/src/lsm-runtime/src/disk_import.cpp \
    $SRC_DIR/src/lsm-runtime/src/vm_import_linux.cpp \
    $SRC_DIR/src/lsm-runtime/src/guest_session_policy_linux.cpp \
    $SRC_DIR/src/lsm-runtime/src/guest_app_sync_linux.cpp \
    $SRC_DIR/src/lsm-runtime/src/webdav_server_linux.cpp \
    $SRC_DIR/src/lsm-runtime/src/updater_linux.cpp"
  # shellcheck disable=SC2086
  $CXX $COMMON $LIB_SOURCES "$SRC_DIR/src/lsm-runtime/src/lsm_cli_linux.cpp" -ldl -o "$BUILD_DIR/bin/lsm"
  # Never copy the CLI binary to LsmManager: argv0 dispatch would make it
  # exec itself forever. The g++ fallback cannot build the Qt6 Manager.
  echo "WARNING: cmake not found; g++ fallback builds the CLI only, NOT the Qt6 Manager." >&2
  cp "$BUILD_DIR/bin/lsm" "$BUILD_DIR/bin/lsmlaunch"
  # shellcheck disable=SC2086
  $CXX $COMMON $LIB_SOURCES "$SRC_DIR/src/lsm-runtime/src/lsmd_linux.cpp" -ldl -o "$BUILD_DIR/bin/lsmd"
  # shellcheck disable=SC2086
  $CXX $COMMON $LIB_SOURCES "$SRC_DIR/tests/lsm_linux_tests.cpp" -ldl -o "$BUILD_DIR/bin/lsm_linux_tests"
  cp "$BUILD_DIR/bin/lsm" "$BUILD_DIR/bin/lsmlaunch" "$BUILD_DIR/bin/lsmd" "$PREFIX/bin/"
  cp -R "$SRC_DIR/src/lsm-manager/." "$PREFIX/share/lsm/manager/"
  cp "$SRC_DIR/packaging/linux/lsm.desktop" "$SRC_DIR/packaging/linux/lsm-mac-app.desktop" "$SRC_DIR/packaging/linux/lsmd.service" "$PREFIX/share/lsm/"
  sed -n 's/.*kLsmVersion = "\([^"]*\)".*/\1/p' "$SRC_DIR/src/lsm-runtime/include/lsm/version.hpp" > "$PREFIX/share/lsm/VERSION"
  cp "$SRC_DIR/packaging/linux/install-user.sh" "$SRC_DIR/packaging/linux/agent-iso.sh" "$SRC_DIR/packaging/linux/installer.sh" "$SRC_DIR/packaging/linux/install-lsm-runtime.sh" "$SRC_DIR/packaging/linux/preserve-settings.sh" "$PREFIX/share/lsm/"
  mkdir -p "$PREFIX/share/lsm/patches"
  cp "$SRC_DIR"/packaging/linux/patches/*.patch "$PREFIX/share/lsm/patches/"
  chmod +x "$PREFIX/share/lsm/install-user.sh" "$PREFIX/share/lsm/agent-iso.sh" "$PREFIX/share/lsm/installer.sh" "$PREFIX/share/lsm/install-lsm-runtime.sh" "$PREFIX/share/lsm/preserve-settings.sh"
  cp "$SRC_DIR/src/lsm-guest/agent/lsm-session-policy.sh" "$SRC_DIR/src/lsm-guest/agent/lsm-tcc-grant.sh" "$SRC_DIR/src/lsm-guest/agent/lsm-sim-tune.sh" "$SRC_DIR/src/lsm-guest/agent/lsm-app-check.sh" "$SRC_DIR/src/lsm-guest/agent/lsm-trim.sh" "$SRC_DIR/src/lsm-guest/agent/lsm-install.sh" "$SRC_DIR/src/lsm-guest/agent/lsm-shrink.sh" "$SRC_DIR/src/lsm-guest/provision/lsm-offline-setup.sh" "$SRC_DIR/src/lsm-guest/provision/lsm-offline-repair.sh" "$SRC_DIR/src/lsm-guest/provision/lsm-stage-installer.sh" "$PREFIX/share/lsm/guest/"
  chmod +x "$PREFIX/share/lsm/guest/lsm-session-policy.sh" "$PREFIX/share/lsm/guest/lsm-tcc-grant.sh" "$PREFIX/share/lsm/guest/lsm-sim-tune.sh" "$PREFIX/share/lsm/guest/lsm-app-check.sh" "$PREFIX/share/lsm/guest/lsm-trim.sh" "$PREFIX/share/lsm/guest/lsm-install.sh" "$PREFIX/share/lsm/guest/lsm-shrink.sh" "$PREFIX/share/lsm/guest/lsm-offline-setup.sh" "$PREFIX/share/lsm/guest/lsm-offline-repair.sh" "$PREFIX/share/lsm/guest/lsm-stage-installer.sh"
  cp "$SRC_DIR/src/lsm-guest-agent/lsm_guest_agent.m" "$SRC_DIR/src/lsm-guest-agent/com.lsm.guestagent.plist" "$SRC_DIR/src/lsm-guest-agent/Info.plist" "$SRC_DIR/src/lsm-guest/agent/lsm-session-policy.sh" "$SRC_DIR/src/lsm-guest/agent/lsm-tcc-grant.sh" "$SRC_DIR/src/lsm-guest/provision/lsm-offline-repair.sh" "$PREFIX/share/lsm/guest-agent/"
  cp "$SRC_DIR/src/lsm-manager/lsm.png" "$PREFIX/share/lsm/guest-agent/" 2>/dev/null || true
  cp "$SRC_DIR/src/lsm-guest-agent/install-in-guest-linux.sh" "$PREFIX/share/lsm/guest-agent/"
  chmod +x "$PREFIX/share/lsm/guest-agent/install-in-guest-linux.sh"
  if [ -f "$SRC_DIR/src/lsm-guest-agent/prebuilt/lsm-guest-agent" ]; then
    cp "$SRC_DIR/src/lsm-guest-agent/prebuilt/lsm-guest-agent" "$PREFIX/share/lsm/guest-agent/lsm-guest-agent"
    chmod +x "$PREFIX/share/lsm/guest-agent/lsm-guest-agent"
  fi
fi

# A stale LsmManager that is byte-identical to the CLI is the old g++
# fallback copy; it would exec itself forever, so remove it.
if [ -f "$PREFIX/bin/LsmManager" ] && [ -f "$PREFIX/bin/lsm" ] && \
   cmp -s "$PREFIX/bin/LsmManager" "$PREFIX/bin/lsm"; then
  echo "WARNING: removing stale $PREFIX/bin/LsmManager (a copy of the lsm CLI, not the Qt6 Manager)." >&2
  rm -f "$PREFIX/bin/LsmManager"
fi
MANAGER_OK=0
[ -x "$PREFIX/bin/LsmManager" ] && MANAGER_OK=1
# VERSION feeds agent-iso.sh VERSION.txt; write it on both build paths
# (the CMake path previously skipped it and ISOs reported "dev").
mkdir -p "$PREFIX/share/lsm"
sed -n 's/.*kLsmVersion = "\([^"]*\)".*/\1/p' \
  "$SRC_DIR/src/lsm-runtime/include/lsm/version.hpp" \
  > "$PREFIX/share/lsm/VERSION"

# LSM names are primary; wsm/wsmd/wsmlaunch/WsmManager stay as compat aliases.
for pair in "wsm lsm" "wsmd lsmd" "wsmlaunch lsmlaunch" "WsmManager LsmManager"; do
  set -- $pair
  [ -e "$PREFIX/bin/$2" ] && ln -sfn "$2" "$PREFIX/bin/$1"
done
mkdir -p "$HOME/.local/share/applications" "$HOME/.local/share/icons/hicolor/256x256/apps" "$HOME/.config/systemd/user"
if [ "$MANAGER_OK" = 1 ]; then
  lsm_install_preserving_user_file "$PREFIX/share/lsm/lsm.desktop" "$HOME/.local/share/applications/lsm.desktop" Exec "$PREFIX/bin/LsmManager"
else
  echo "WARNING: Manager not installed; desktop entry not created/updated." >&2
fi
# Generic rootless-window identity (unknown bundle ID): taskbar icon
# fallback matching the compositor's lsm-mac-app app_id/WM_CLASS.
lsm_install_preserving_user_file "$PREFIX/share/lsm/lsm-mac-app.desktop" "$HOME/.local/share/applications/lsm-mac-app.desktop" Exec "$PREFIX/bin/LsmManager"
lsm_install_preserving_user_file "$PREFIX/share/lsm/lsmd.service" "$HOME/.config/systemd/user/lsmd.service" ExecStart "$PREFIX/bin/lsmd"
# LSM Manager shortcut on the Linux desktop (idempotent; respects the XDG
# desktop directory and never overwrites a foreign file).
if [ "$MANAGER_OK" = 1 ] && [ -x "$PREFIX/bin/lsm" ]; then
  "$PREFIX/bin/lsm" desktop-shortcut || echo "WARNING: desktop shortcut could not be created." >&2
fi
if [ -f "$PREFIX/share/lsm/manager/lsm.png" ] && [ ! -f "$HOME/.local/share/icons/hicolor/256x256/apps/lsm.png" ]; then
  cp "$PREFIX/share/lsm/manager/lsm.png" "$HOME/.local/share/icons/hicolor/256x256/apps/lsm.png"
fi
lsm_preserve_finish
lsm_enforce_no_login_autostart

# An already-running lsmd keeps old code in memory after an update (this
# once made a re-import miss the runtime-asset fix). Restart a daemon
# running from this prefix so the new binary actually takes over. QEMU
# guests are separate processes and keep running.
# A zombie counts as exited: kill -0 keeps succeeding on it until its
# parent reaps it, which would stall the restart and then fail it.
lsm_pid_alive() {
  [ -d "/proc/$1" ] || return 1
  state=$(awk '{print $3}' "/proc/$1/stat" 2>/dev/null || true)
  [ -n "$state" ] && [ "$state" != Z ]
}
if command -v systemctl >/dev/null 2>&1 && \
   systemctl --user is-active --quiet lsmd.service 2>/dev/null; then
  systemctl --user restart lsmd.service || \
    echo "WARNING: could not restart lsmd.service; restart it manually." >&2
else
  # Signal every lsmd running from this prefix, then wait for exactly
  # those pids. Waiting on pgrep -x lsmd as a whole and starting the
  # new daemon after a fixed timeout left the old (deleted-binary)
  # daemon alive next to the new one when it ignored SIGTERM, and
  # the two then fought over QMP/agent state (2026-12-07). Escalate
  # to SIGKILL per pid and start exactly one new daemon only after
  # all of them are gone.
  LSMD_PIDS=""
  for pid in $(pgrep -x lsmd 2>/dev/null || true); do
    exe=$(readlink "/proc/$pid/exe" 2>/dev/null || true)
    case "$exe" in
      "$PREFIX/bin/lsmd"|"$PREFIX/bin/lsmd (deleted)")
        echo "Restarting running lsmd (pid $pid) to load the updated binary."
        kill "$pid" 2>/dev/null || true
        LSMD_PIDS="$LSMD_PIDS $pid"
        ;;
    esac
  done
  if [ -n "$LSMD_PIDS" ]; then
    for pid in $LSMD_PIDS; do
      i=0
      while [ "$i" -lt 50 ] && lsm_pid_alive "$pid"; do
        sleep 0.2; i=$((i+1))
      done
      if lsm_pid_alive "$pid"; then
        # Re-verify the executable before SIGKILL so a recycled pid
        # belonging to something else is never killed.
        exe=$(readlink "/proc/$pid/exe" 2>/dev/null || true)
        case "$exe" in
          "$PREFIX/bin/lsmd"|"$PREFIX/bin/lsmd (deleted)")
            echo "lsmd (pid $pid) did not exit after SIGTERM; sending SIGKILL."
            kill -9 "$pid" 2>/dev/null || true
            ;;
        esac
        i=0
        while [ "$i" -lt 50 ] && lsm_pid_alive "$pid"; do
          sleep 0.2; i=$((i+1))
        done
      fi
      if lsm_pid_alive "$pid"; then
        echo "ERROR: lsmd (pid $pid) is still running; not starting another daemon." >&2
        exit 1
      fi
    done
    nohup "$PREFIX/bin/lsmd" >/dev/null 2>&1 &
  fi
fi
echo "Linux Subsystem for macOS installed to $PREFIX"
echo "CLI:     $PREFIX/bin/lsm doctor"
if [ "$MANAGER_OK" = 1 ]; then
  echo "Manager: $PREFIX/bin/LsmManager"
else
  echo "Manager: NOT INSTALLED (Qt6 Widgets/WebEngine required;" >&2
  echo "         Arch: qt6-base qt6-webengine; Fedora: qt6-qtbase-devel qt6-qtwebengine-devel;" >&2
  echo "         Debian/Ubuntu: qt6-base-dev libqt6webenginewidgets6-dev)" >&2
  if [ "${LSM_ALLOW_NO_MANAGER:-0}" != 1 ]; then
    echo "ERROR: failing because the Manager is missing. Re-run with LSM_ALLOW_NO_MANAGER=1 for an explicit CLI-only install." >&2
    exit 1
  fi
  echo "Continuing CLI-only because LSM_ALLOW_NO_MANAGER=1." >&2
fi
