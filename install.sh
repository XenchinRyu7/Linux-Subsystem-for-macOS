#!/bin/bash
# Linux Subsystem for macOS — one-line installer.
#
#   /bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Long0823-1/Linux-Subsystem-for-macOS/main/install.sh)"
#
# Shows an install dialog (start confirmation, install location,
# progress, failure reason + retry, completion, Manager launch) when a
# GUI is available; otherwise it explains why and falls back to the
# terminal. Re-running updates in place and never touches existing VM
# data (~/.local/share/lsm runtime / imported VMs are preserved).
set -u

REPO_URL="${LSM_INSTALL_REPO:-https://github.com/Long0823-1/Linux-Subsystem-for-macOS.git}"
BRANCH="${LSM_INSTALL_BRANCH:-main}"
PREFIX="${LSM_INSTALL_PREFIX:-$HOME/.local}"
SRC_DIR="${LSM_INSTALL_SRC:-$HOME/.local/share/lsm-src}"
ASSUME_YES=0
NO_GUI=0
NO_LAUNCH="${LSM_INSTALL_NO_LAUNCH:-0}"
DRY_RUN=0
RESET_SETTINGS="${LSM_RESET_SETTINGS:-0}"
ONE_LINER='/bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Long0823-1/Linux-Subsystem-for-macOS/main/install.sh)"'

while [ $# -gt 0 ]; do
  case "$1" in
    --prefix) PREFIX="$2"; shift 2 ;;
    --src) SRC_DIR="$2"; shift 2 ;;
    --branch) BRANCH="$2"; shift 2 ;;
    --yes|-y) ASSUME_YES=1; shift ;;
    --no-gui) NO_GUI=1; shift ;;
    --no-launch) NO_LAUNCH=1; shift ;;
    --dry-run) DRY_RUN=1; shift ;;
    --reset-settings) RESET_SETTINGS=1; shift ;;
    --help|-h)
      cat <<EOF
Linux Subsystem for macOS installer
Usage: install.sh [--prefix DIR] [--src DIR] [--branch NAME]
                  [--yes] [--no-gui] [--no-launch] [--dry-run] [--reset-settings]
One-line install:
  $ONE_LINER
Existing settings are preserved on reinstall/update. Use
--reset-settings only to explicitly reset them (a backup is kept).
EOF
      exit 0 ;;
    *) echo "Unknown option: $1 (see --help)" >&2; exit 2 ;;
  esac
done

log() { printf '%s\n' "$*"; }
# Progress protocol for the dialog: "PCT<TAB>text" lines on fd 3 when set.
progress() {
  log "[$1%] $2"
  if [ -n "${PROGRESS_FD:-}" ]; then printf '%s\t%s\n' "$1" "$2" >&3; fi
}

# ---------------------------------------------------------------- dialog
DIALOG_BIN=""
DIALOG_KIND=""
build_qt_dialog() {
  command -v g++ >/dev/null 2>&1 || return 1
  local inc="" libdir=""
  if command -v pkg-config >/dev/null 2>&1 && pkg-config --exists Qt6Widgets 2>/dev/null; then
    inc="$(pkg-config --cflags Qt6Widgets)"; libdir="$(pkg-config --libs Qt6Widgets)"
  elif [ -d /usr/include/qt6/QtWidgets ]; then
    inc="-I/usr/include/qt6 -I/usr/include/qt6/QtWidgets -I/usr/include/qt6/QtGui -I/usr/include/qt6/QtCore -fPIC"
    libdir="-lQt6Widgets -lQt6Gui -lQt6Core"
  else
    return 1
  fi
  local dir; dir="$(mktemp -d)" || return 1
  cat > "$dir/dialog.cpp" <<'CPP'
#include <QApplication>
#include <QDialog>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QProgressBar>
#include <QPlainTextEdit>
#include <QSocketNotifier>
#include <unistd.h>
#include <cstdio>
int main(int argc, char** argv) {
  QApplication app(argc, argv);
  QString mode = argc > 1 ? argv[1] : "message";
  auto arg = [&](int i) { return i < argc ? QString::fromUtf8(argv[i]) : QString(); };
  QDialog d;
  d.setWindowTitle("Linux Subsystem for macOS — Installer");
  d.resize(560, mode == "progress" ? 380 : 300);
  auto* lay = new QVBoxLayout(&d);
  auto* title = new QLabel("<b>Linux Subsystem for macOS</b>");
  title->setStyleSheet("font-size:18px");
  lay->addWidget(title);
  if (mode == "confirm") {
    auto* body = new QLabel(arg(2));
    body->setWordWrap(true);
    lay->addWidget(body);
    lay->addWidget(new QLabel("Install location (prefix):"));
    auto* prefix = new QLineEdit(arg(3));
    lay->addWidget(prefix);
    auto* row = new QHBoxLayout();
    auto* cancel = new QPushButton("Cancel");
    auto* install = new QPushButton("Install");
    install->setDefault(true);
    row->addStretch(); row->addWidget(cancel); row->addWidget(install);
    lay->addLayout(row);
    QObject::connect(cancel, &QPushButton::clicked, &d, &QDialog::reject);
    QObject::connect(install, &QPushButton::clicked, [&] {
      printf("%s\n", prefix->text().toUtf8().constData());
      fflush(stdout);
      d.accept();
    });
    return d.exec() == QDialog::Accepted ? 0 : 1;
  }
  if (mode == "progress") {
    auto* status = new QLabel("Preparing…");
    status->setWordWrap(true);
    lay->addWidget(status);
    auto* bar = new QProgressBar();
    bar->setRange(0, 0);
    lay->addWidget(bar);
    auto* log = new QPlainTextEdit();
    log->setReadOnly(true);
    lay->addWidget(log);
    auto* row = new QHBoxLayout();
    auto* retry = new QPushButton("Retry");
    auto* close = new QPushButton("Close");
    retry->hide(); close->hide();
    row->addStretch(); row->addWidget(retry); row->addWidget(close);
    lay->addLayout(row);
    int result = 1;
    QObject::connect(retry, &QPushButton::clicked, [&] { result = 3; d.accept(); });
    QObject::connect(close, &QPushButton::clicked, [&] { d.accept(); });
    auto* notifier = new QSocketNotifier(STDIN_FILENO, QSocketNotifier::Read, &d);
    QObject::connect(notifier, &QSocketNotifier::activated, [&] {
      char buf[8192];
      ssize_t n = read(STDIN_FILENO, buf, sizeof(buf) - 1);
      if (n <= 0) { notifier->setEnabled(false); return; }
      buf[n] = 0;
      for (QString line : QString::fromUtf8(buf).split('\n')) {
        if (line.isEmpty()) continue;
        if (line.startsWith("DONE")) {
          bar->setRange(0, 100); bar->setValue(100);
          status->setText(line.mid(5));
          close->setText("Open Manager"); close->show();
          result = 0;
        } else if (line.startsWith("FAIL")) {
          bar->setRange(0, 100); bar->setValue(0);
          status->setText(line.mid(5));
          retry->show(); close->setText("Close"); close->show();
          result = 1;
        } else {
          int tab = line.indexOf('\t');
          if (tab > 0) {
            bool ok = false; int pct = line.left(tab).toInt(&ok);
            if (ok && pct >= 0) { bar->setRange(0, 100); bar->setValue(pct); }
            status->setText(line.mid(tab + 1));
            log->appendPlainText(line.mid(tab + 1));
          } else {
            log->appendPlainText(line);
          }
        }
      }
    });
    d.exec();
    return result;
  }
  // message mode: arg2 = text, arg3 = primary button label
  auto* body = new QLabel(arg(2));
  body->setWordWrap(true);
  lay->addWidget(body);
  auto* row = new QHBoxLayout();
  auto* cancel = new QPushButton("Close");
  auto* ok = new QPushButton(arg(3).isEmpty() ? "OK" : arg(3));
  ok->setDefault(true);
  row->addStretch(); row->addWidget(cancel); row->addWidget(ok);
  lay->addLayout(row);
  QObject::connect(cancel, &QPushButton::clicked, &d, &QDialog::reject);
  QObject::connect(ok, &QPushButton::clicked, &d, &QDialog::accept);
  return d.exec() == QDialog::Accepted ? 0 : 1;
}
CPP
  # shellcheck disable=SC2086
  if g++ -std=c++17 -O1 -fPIC $inc "$dir/dialog.cpp" -o "$dir/lsm-install-dialog" $libdir 2>"$dir/build.log"; then
    DIALOG_BIN="$dir/lsm-install-dialog"; DIALOG_KIND="qt"; return 0
  fi
  return 1
}
detect_dialog() {
  [ "$NO_GUI" = 1 ] && { GUI_REASON="--no-gui was given"; return 1; }
  if [ -z "${DISPLAY:-}" ] && [ -z "${WAYLAND_DISPLAY:-}" ]; then
    GUI_REASON="no DISPLAY/WAYLAND_DISPLAY (no GUI session)"; return 1
  fi
  if build_qt_dialog; then return 0; fi
  if command -v zenity >/dev/null 2>&1; then DIALOG_KIND="zenity"; return 0; fi
  if command -v kdialog >/dev/null 2>&1; then DIALOG_KIND="kdialog"; return 0; fi
  GUI_REASON="no Qt6 Widgets development files, zenity, or kdialog found"
  return 1
}
GUI_REASON=""
USE_GUI=0
if detect_dialog; then USE_GUI=1; else log "Install dialog unavailable: $GUI_REASON. Continuing in the terminal."; fi

dialog_confirm() { # $1 = body text; echoes chosen prefix, rc 0 = install
  if [ "$USE_GUI" = 1 ] && [ "$DIALOG_KIND" = qt ]; then
    "$DIALOG_BIN" confirm "$1" "$PREFIX"
  elif [ "$USE_GUI" = 1 ] && [ "$DIALOG_KIND" = zenity ]; then
    zenity --question --title="Linux Subsystem for macOS — Installer" --text="$1" --ok-label="Install" --cancel-label="Cancel" \
      && printf '%s\n' "$PREFIX"
  elif [ "$USE_GUI" = 1 ] && [ "$DIALOG_KIND" = kdialog ]; then
    kdialog --title "Linux Subsystem for macOS — Installer" --yesno "$1" \
      && printf '%s\n' "$PREFIX"
  else
    printf '%s\nInstall to %s? [y/N] ' "$1" "$PREFIX" >&2
    local ans; read -r ans </dev/tty || ans=""
    case "$ans" in y|Y|yes|YES) printf '%s\n' "$PREFIX" ;; *) return 1 ;; esac
  fi
}
dialog_message() { # $1 = text, $2 = primary label; rc 0 = primary
  if [ "$USE_GUI" = 1 ] && [ "$DIALOG_KIND" = qt ]; then
    "$DIALOG_BIN" message "$1" "$2"
  elif [ "$USE_GUI" = 1 ] && [ "$DIALOG_KIND" = zenity ]; then
    zenity --question --title="Linux Subsystem for macOS — Installer" --text="$1" --ok-label="$2" --cancel-label="Close"
  elif [ "$USE_GUI" = 1 ] && [ "$DIALOG_KIND" = kdialog ]; then
    kdialog --title "Linux Subsystem for macOS — Installer" --yesno "$1"
  else
    printf '%s\n' "$1" >&2
    return 1
  fi
}

# ---------------------------------------------------------------- deps
missing_deps() {
  local missing=""
  for c in git curl g++ cmake tar ssh scp ssh-keygen qemu-img mcopy; do command -v "$c" >/dev/null 2>&1 || missing="$missing $c"; done
  if ! { [ -d /usr/include/qt6/QtWidgets ] && [ -d /usr/include/qt6/QtWebEngineWidgets ]; } \
     && ! { command -v pkg-config >/dev/null 2>&1 && pkg-config --exists Qt6Widgets Qt6WebEngineWidgets 2>/dev/null; }; then
    missing="$missing qt6"
  fi
  if ! command -v bsdtar >/dev/null 2>&1 && ! command -v xorriso >/dev/null 2>&1; then
    missing="$missing bsdtar-or-xorriso"
  fi
  printf '%s' "$missing"
}
dep_install_command() {
  # Graphical sudo prompt when the dialog is in use, so the password
  # prompt is visible instead of hiding behind the progress dialog.
  local sudo="sudo"
  if [ "$USE_GUI" = 1 ] && command -v pkexec >/dev/null 2>&1; then sudo="pkexec"; fi
  if command -v pacman >/dev/null 2>&1; then
    echo "$sudo pacman -S --needed git curl gcc cmake ninja qt6-base qt6-webengine tar openssh qemu-img mtools libarchive spice libslirp libcacard vulkan-icd-loader libx11 libxrandr wayland"
  elif command -v apt-get >/dev/null 2>&1; then
    echo "$sudo apt-get update && $sudo apt-get install -y git curl g++ cmake ninja-build qt6-base-dev libqt6webenginewidgets6-dev tar openssh-client qemu-utils mtools libarchive-tools libspice-server1 libslirp0 libcacard0 libvulkan1 libx11-6 libxrandr2 libwayland-client0"
  elif command -v dnf >/dev/null 2>&1; then
    echo "$sudo dnf install -y git curl gcc-c++ cmake ninja-build qt6-qtbase-devel qt6-qtwebengine-devel qt6-qttools tar openssh-clients qemu-img mtools bsdtar spice-server libslirp libcacard vulkan-loader libX11 libXrandr libwayland-client wl-clipboard 7zip"
  else
    echo ""
  fi
}

# ---------------------------------------------------------------- source
# $SRC_DIR is an installer-managed checkout. When it cannot be updated in
# place (local changes, local commits, a diverged/shallow history, a
# different remote, or a non-git tree), move it aside untouched to a
# timestamped backup and clone fresh, instead of failing on every retry.
BACKUP_PATH=""
backup_source() { # $1 = reason; sets BACKUP_PATH
  local stamp n=1
  stamp="$(date +%Y%m%d-%H%M%S)"
  BACKUP_PATH="$SRC_DIR.backup-$stamp"
  while [ -e "$BACKUP_PATH" ]; do BACKUP_PATH="$SRC_DIR.backup-$stamp-$n"; n=$((n + 1)); done
  progress 30 "Existing source cannot be updated in place ($1)."
  progress 30 "Moving it aside untouched to: $BACKUP_PATH"
  mv "$SRC_DIR" "$BACKUP_PATH"
}
clone_source() { # clone into a temp sibling, then move into place
  local tmp="$SRC_DIR.clone-$$"
  rm -rf "$tmp"
  mkdir -p "$(dirname "$SRC_DIR")"
  if git clone --depth 1 --branch "$BRANCH" "$REPO_URL" "$tmp"; then
    mv "$tmp" "$SRC_DIR"
  else
    rm -rf "$tmp"
    return 1
  fi
}
fetch_source() {
  if [ -d "$SRC_DIR/.git" ]; then
    local remote dirty reason=""
    remote="$(git -C "$SRC_DIR" remote get-url origin 2>/dev/null || echo "")"
    if [ "$remote" != "$REPO_URL" ]; then
      reason="different origin remote"
    elif ! git -C "$SRC_DIR" fetch -q origin "$BRANCH"; then
      reason="fetch failed"
    else
      dirty="$(git -C "$SRC_DIR" status --porcelain 2>/dev/null)"
      if [ -n "$dirty" ]; then
        reason="local changes"
      elif git -C "$SRC_DIR" checkout -q "$BRANCH" 2>/dev/null \
        && git -C "$SRC_DIR" -c advice.diverging=false merge --ff-only -q FETCH_HEAD 2>/dev/null; then
        return 0
      else
        reason="local commits or diverged history"
      fi
    fi
    backup_source "$reason" || return 1
    if clone_source; then
      progress 35 "Updated source fetched. Previous source preserved at: $BACKUP_PATH"
      return 0
    fi
    log "Fresh clone failed; restoring previous source from: $BACKUP_PATH"
    rm -rf "$SRC_DIR"
    mv "$BACKUP_PATH" "$SRC_DIR" || log "Restore failed; previous source remains at: $BACKUP_PATH"
    return 1
  elif [ -e "$SRC_DIR" ]; then
    # Non-git tree in the managed location: preserve and replace it.
    backup_source "not a git checkout" || return 1
    if clone_source; then
      progress 35 "Updated source fetched. Previous source preserved at: $BACKUP_PATH"
      return 0
    fi
    log "Fresh clone failed; restoring previous source from: $BACKUP_PATH"
    rm -rf "$SRC_DIR"
    mv "$BACKUP_PATH" "$SRC_DIR" || log "Restore failed; previous source remains at: $BACKUP_PATH"
    return 1
  else
    clone_source
  fi
}

# ---------------------------------------------------------------- steps
run_install() {
  local missing; missing="$(missing_deps)"
  if [ -n "$missing" ]; then
    progress 5 "Missing dependencies:$missing"
    local cmd; cmd="$(dep_install_command)"
    if [ -z "$cmd" ]; then
      log "No supported package manager found. Install manually:$missing (Qt6 Widgets + WebEngine development files)."
      return 1
    fi
    log "Installing dependencies: $cmd"
    if [ "$DRY_RUN" = 1 ]; then log "(dry-run) would run: $cmd"; return 0; fi
    if ! eval "$cmd"; then
      log "Dependency installation failed. Run it manually, then re-run:"
      log "  $cmd"
      log "  $ONE_LINER"
      return 1
    fi
    missing="$(missing_deps)"
    if [ -n "$missing" ]; then log "Still missing:$missing"; return 1; fi
  fi
  progress 15 "Dependencies OK"
  if [ "$DRY_RUN" = 1 ]; then
    log "(dry-run) would fetch $REPO_URL ($BRANCH) into $SRC_DIR"
    log "(dry-run) would build and install into $PREFIX"
    log "(dry-run) would create desktop entry + LSM desktop shortcut and launch Manager"
    return 0
  fi
  progress 25 "Fetching Linux Subsystem for macOS…"
  fetch_source || return 1
  progress 45 "Building and installing into $PREFIX…"
  LSM_INSTALL_PREFIX="$PREFIX" LSM_RESET_SETTINGS="$RESET_SETTINGS" sh "$SRC_DIR/packaging/linux/build-user.sh" || return 1
  progress 90 "Desktop entry and LSM shortcut created"
  if [ ! -x "$PREFIX/bin/LsmManager" ]; then
    log "LsmManager was not installed (Qt6 Manager missing). See the build output above."
    return 1
  fi
  progress 100 "Installed"
  return 0
}

# Run install, capturing output so the failure reason can be shown in
# both the dialog and the terminal (not just "re-run" guidance).
FAIL_REASON=""
run_install_logged() {
  local logf rc
  logf="$(mktemp)" || { run_install; return $?; }
  set -o pipefail
  run_install 2>&1 | tee "$logf"
  rc=$?
  set +o pipefail
  if [ "$rc" -ne 0 ]; then
    FAIL_REASON="$(grep -v '^hint:' "$logf" | grep -v '^\s*$' | tail -n 8)"
    [ -n "$FAIL_REASON" ] || FAIL_REASON="installer exited with code $rc (no error output)"
    log "Failure reason:"
    printf '%s\n' "$FAIL_REASON" | sed 's/^/  /'
  fi
  rm -f "$logf"
  return "$rc"
}

# ---------------------------------------------------------------- main
MISSING="$(missing_deps)"
CONFIRM_TEXT="Install Linux Subsystem for macOS (Like WSL — but for macOS apps)?

• Downloads the source and builds it.
• Installs the Manager, CLI and daemon.
• Creates a desktop entry and an LSM
  shortcut on your desktop.
• Existing settings and VM data are preserved;
  re-running updates in place without resetting them."
if [ "$RESET_SETTINGS" = 1 ]; then
  CONFIRM_TEXT="$CONFIRM_TEXT

WARNING: --reset-settings was given. LSM settings will be reset
(a settings backup is kept; VM disks are not deleted)."
fi
if [ -n "$MISSING" ]; then
  CONFIRM_TEXT="$CONFIRM_TEXT

Missing dependencies:$MISSING — the installer will ask for sudo to install them."
fi

if [ "$ASSUME_YES" != 1 ] && [ "$DRY_RUN" != 1 ]; then
  CHOSEN="$(dialog_confirm "$CONFIRM_TEXT")" || { log "Installation cancelled."; exit 1; }
  [ -n "$CHOSEN" ] && PREFIX="$CHOSEN"
fi
log "Installing Linux Subsystem for macOS into $PREFIX"

ATTEMPT=0
while :; do
  ATTEMPT=$((ATTEMPT + 1))
  if [ "$USE_GUI" = 1 ] && [ "$DIALOG_KIND" = qt ] && [ "$DRY_RUN" != 1 ]; then
    # Progress dialog fed through a pipe; fd 3 carries progress lines.
    rm -f "${TMPDIR:-/tmp}/lsm-install-dialog.rc"
    exec 3> >( "$DIALOG_BIN" progress; echo $? > "${TMPDIR:-/tmp}/lsm-install-dialog.rc" )
    PROGRESS_FD=1
    if run_install_logged; then
      printf 'DONE\tInstallation complete. Open the Manager to set up macOS.\n' >&3
      exec 3>&-
      while [ ! -f "${TMPDIR:-/tmp}/lsm-install-dialog.rc" ]; do sleep 1; done
      RC="$(cat "${TMPDIR:-/tmp}/lsm-install-dialog.rc" 2>/dev/null || echo 1)"
      rm -f "${TMPDIR:-/tmp}/lsm-install-dialog.rc"
      break
    else
      printf 'FAIL\tInstallation failed. Reason:\n%s\n\nFix it, then Retry. Re-run any time with:\n%s\n' "$FAIL_REASON" "$ONE_LINER" >&3
      exec 3>&-
      while [ ! -f "${TMPDIR:-/tmp}/lsm-install-dialog.rc" ]; do sleep 1; done
      RC="$(cat "${TMPDIR:-/tmp}/lsm-install-dialog.rc" 2>/dev/null || echo 1)"
      rm -f "${TMPDIR:-/tmp}/lsm-install-dialog.rc"
      if [ "$RC" = 3 ] && [ "$ATTEMPT" -lt 3 ]; then log "Retrying…"; continue; fi
      if [ "$RC" = 3 ]; then log "Giving up after $ATTEMPT attempts; not retrying the same failure."; fi
      log "Installation failed. Re-run with:"
      log "  $ONE_LINER"
      exit 1
    fi
  else
    if run_install_logged; then break; fi
    if [ "$ATTEMPT" -lt 3 ] && [ "$USE_GUI" = 1 ] && dialog_message "Installation failed. Reason:
$FAIL_REASON

Fix it, then choose Retry — or re-run:
$ONE_LINER" "Retry"; then
      log "Retrying…"; continue
    fi
    log "Installation failed. Re-run with:"
    log "  $ONE_LINER"
    exit 1
  fi
done

log "Linux Subsystem for macOS installed to $PREFIX"
log "Manager: $PREFIX/bin/LsmManager"
log "CLI:     $PREFIX/bin/lsm doctor"
# Reinstall/update with an existing VM must open the normal Manager
# screen, not the setup wizard: settings/VM data were preserved, so
# showing first-time setup makes it look like everything was reset.
existing_vm() {
  local cfg root vm_disk
  for cfg in "${XDG_CONFIG_HOME:-$HOME/.config}/lsm/root.txt" \
             "${XDG_CONFIG_HOME:-$HOME/.config}/wsm/root.txt"; do
    if [ -f "$cfg" ]; then
      IFS= read -r root < "$cfg" || root=""
      if [ -n "$root" ]; then
        for vm_disk in "$root"/runtime/reims-ctl/vms/*/disk.qcow2; do
          [ -f "$vm_disk" ] && return 0
        done
      fi
    fi
  done
  for root in "$PREFIX/share/lsm" "$HOME/.local/share/lsm" "$HOME/.local/share/wsm"; do
    for vm_disk in "$root"/runtime/reims-ctl/vms/*/disk.qcow2; do
      [ -f "$vm_disk" ] && return 0
    done
  done
  return 1
}
if [ "$NO_LAUNCH" != 1 ] && [ "$DRY_RUN" != 1 ]; then
  if [ -n "${DISPLAY:-}" ] || [ -n "${WAYLAND_DISPLAY:-}" ]; then
    log "Opening LSM Manager…"
    if [ "$RESET_SETTINGS" != 1 ] && existing_vm; then
      nohup "$PREFIX/bin/LsmManager" >/dev/null 2>&1 &
    else
      nohup "$PREFIX/bin/LsmManager" --setup >/dev/null 2>&1 &
    fi
  else
    log "No GUI session; start the Manager later with: $PREFIX/bin/LsmManager"
  fi
fi
