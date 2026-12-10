#!/bin/sh
# Build the Linux Subsystem for macOS runtime: the runtime control,
# the custom QEMU with the LSM graphics device, and the GPU library.
# It is built from the upstream graphics-runtime sources (see
# THIRD_PARTY_NOTICES.md for the upstream project and its license);
# their scripts/install-ctl.sh does the build and may ask to install
# distro packages / Rust via sudo/rustup.
#
# The runtime is kept under its own root so the daemon, CLI and
# provisioner agree on paths (the internal directory and binary
# names are upstream's and stay as they are):
#   $LSM_ROOT/runtime/reims-ctl/{qemu/current,vms,installers}
#   $LSM_ROOT/cache/cargo/bin/reims-ctl
# Override with LSM_ROOT, LSM_RUNTIME_SRC (checkout),
# LSM_RUNTIME_REPO. LSM_REIMS_SRC / LSM_REIMS_REPO still work.
set -eu

LSM_ROOT=${LSM_ROOT:-"${XDG_DATA_HOME:-$HOME/.local/share}/lsm"}
SRC=${LSM_RUNTIME_SRC:-${LSM_REIMS_SRC:-"$HOME/reims-vgpu"}}
REPO=${LSM_RUNTIME_REPO:-${LSM_REIMS_REPO:-"https://github.com/steelbrain/reims-vgpu"}}

if [ ! -d "$SRC/.git" ]; then
  git clone "$REPO" "$SRC"
fi

# LSM patches on the upstream checkout (idempotent):
# - lsm-*.patch: applied to reims-vgpu (120 Hz guest refresh allowance,
#   "Linux Subsystem for macOS" desktop window title).
# - metal2vulkan-*.patch: applied to a local checkout of steelbrain/metal2vulkan
#   at the exact rev pinned in Cargo.toml, wired via Cargo [patch] (hybrid
#   AMD+NVIDIA VK_INCOMPLETE fix, WSM issue #161).
# - qemu-*.patch: applied to vendor/qemu after initializing the submodule
#   (1 ms USB keyboard polling).
SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
for patch in "$SCRIPT_DIR"/patches/*.patch; do
  [ -f "$patch" ] || continue
  base=$(basename "$patch")
  case "$base" in
    metal2vulkan-*.patch|qemu-*.patch) continue ;;
  esac
  if git -C "$SRC" apply --reverse --check "$patch" 2>/dev/null; then
    echo "patch already applied: $base"
  elif git -C "$SRC" apply --check "$patch" 2>/dev/null; then
    git -C "$SRC" apply "$patch"
    echo "patch applied: $base"
  elif [ "$base" = lsm-window-title.patch ] &&
       grep -rq 'pub const TITLE: &str = "Linux Subsystem for macOS"' \
         "$SRC/crates" 2>/dev/null; then
    echo "patch already applied: $base"
  elif [ "$base" = lsm-window-title.patch ] &&
       grep -rlq 'pub const TITLE: &str = "Reims vGPU"' \
         "$SRC/crates" 2>/dev/null; then
    # Older upstream checkout whose surrounding test code differs:
    # retitle the constant directly (that is the whole user-visible
    # change; the patch's test updates are not needed to build).
    grep -rl 'pub const TITLE: &str = "Reims vGPU"' "$SRC/crates" |
      while IFS= read -r f; do
        sed -i 's/pub const TITLE: &str = "Reims vGPU";/pub const TITLE: \&str = "Linux Subsystem for macOS";/' "$f"
      done
    grep -rq 'pub const TITLE: &str = "Linux Subsystem for macOS"' \
      "$SRC/crates"
    echo "patch applied (title constant): $base"
  else
    echo "error: $patch neither applies nor is already applied in $SRC" >&2
    echo "upstream moved; refresh the patch, or set LSM_RUNTIME_SRC to a checkout it fits" >&2
    exit 1
  fi
done

mkdir -p "$LSM_ROOT/runtime" "$LSM_ROOT/cache/cargo"

# metal2vulkan patches (hybrid GPU VK_INCOMPLETE fix, WSM issue #161)
M2V_REV=$(sed -nE 's|^metal2vulkan-runtime[[:space:]]*=.*rev[[:space:]]*=[[:space:]]*"([0-9a-f]+)".*|\1|p' "$SRC/Cargo.toml" | head -n 1)
M2V_REPO=${LSM_METAL2VULKAN_REPO:-"https://github.com/steelbrain/metal2vulkan"}
M2V_SRC=${LSM_METAL2VULKAN_SRC:-"$LSM_ROOT/cache/metal2vulkan-src"}
HAS_M2V_PATCH=0
for patch in "$SCRIPT_DIR"/patches/metal2vulkan-*.patch; do
  [ -f "$patch" ] && HAS_M2V_PATCH=1
done
if [ "$HAS_M2V_PATCH" = 1 ] && [ -n "$M2V_REV" ]; then
  if [ ! -d "$M2V_SRC/.git" ]; then
    git clone "$M2V_REPO" "$M2V_SRC"
  fi
  if ! git -C "$M2V_SRC" cat-file -e "${M2V_REV}^{commit}" 2>/dev/null; then
    git -C "$M2V_SRC" fetch origin "$M2V_REV" || git -C "$M2V_SRC" fetch origin
  fi
  CUR_M2V=$(git -C "$M2V_SRC" rev-parse HEAD 2>/dev/null || echo "")
  if [ "$CUR_M2V" != "$M2V_REV" ]; then
    git -C "$M2V_SRC" checkout --force --detach "$M2V_REV"
  fi
  M2V_NEED_PATCH_SECTION=0
  for patch in "$SCRIPT_DIR"/patches/metal2vulkan-*.patch; do
    [ -f "$patch" ] || continue
    base=$(basename "$patch")
    if git -C "$M2V_SRC" apply --reverse --check "$patch" 2>/dev/null; then
      echo "metal2vulkan patch already applied: $base"
      M2V_NEED_PATCH_SECTION=1
    elif git -C "$M2V_SRC" apply --check "$patch" 2>/dev/null; then
      git -C "$M2V_SRC" apply "$patch"
      echo "metal2vulkan patch applied: $base"
      M2V_NEED_PATCH_SECTION=1
    elif [ "$base" = metal2vulkan-vk-incomplete.patch ] &&
         grep -q 'fn enumerate_raw' "$M2V_SRC/crates/metal2vulkan-runtime/src/instance.rs" 2>/dev/null; then
      echo "metal2vulkan patch already present upstream: $base"
    else
      echo "error: $patch neither applies nor is already applied in $M2V_SRC ($M2V_REV)" >&2
      exit 1
    fi
  done
  if [ "$M2V_NEED_PATCH_SECTION" = 1 ] &&
     ! grep -q '^\[patch\."https://github\.com/steelbrain/metal2vulkan"\]' "$SRC/Cargo.toml"; then
    cat >> "$SRC/Cargo.toml" <<EOF

# LSM: patched metal2vulkan (hybrid GPU VK_INCOMPLETE fix, WSM issue #161).
[patch."https://github.com/steelbrain/metal2vulkan"]
metal2vulkan = { path = "$M2V_SRC/crates/metal2vulkan" }
metal2vulkan-runtime = { path = "$M2V_SRC/crates/metal2vulkan-runtime" }
metal2vulkan-air = { path = "$M2V_SRC/crates/metal2vulkan-air" }
EOF
    echo "wired Cargo [patch] to $M2V_SRC in $SRC/Cargo.toml"
  fi
fi

# QEMU patches (vendor/qemu submodule, e.g. 1 ms USB keyboard polling)
HAS_QEMU_PATCH=0
for patch in "$SCRIPT_DIR"/patches/qemu-*.patch; do
  [ -f "$patch" ] && HAS_QEMU_PATCH=1
done
SKIP_QEMU_ARG=0
for arg in "$@"; do
  [ "$arg" = "--skip-qemu" ] && SKIP_QEMU_ARG=1
done
if [ "$HAS_QEMU_PATCH" = 1 ] && [ "$SKIP_QEMU_ARG" = 0 ]; then
  if [ ! -f "$SRC/vendor/qemu/configure" ]; then
    echo "Initializing vendor/qemu submodule for LSM QEMU patches..."
    git -C "$SRC" submodule update --init --depth 1 vendor/qemu || \
      git -C "$SRC" submodule update --init vendor/qemu
  fi
  for patch in "$SCRIPT_DIR"/patches/qemu-*.patch; do
    [ -f "$patch" ] || continue
    base=$(basename "$patch")
    if git -C "$SRC/vendor/qemu" apply --reverse --check "$patch" 2>/dev/null; then
      echo "qemu patch already applied: $base"
    elif git -C "$SRC/vendor/qemu" apply --check "$patch" 2>/dev/null; then
      git -C "$SRC/vendor/qemu" apply "$patch"
      echo "qemu patch applied: $base"
    else
      echo "error: $patch neither applies nor is already applied in $SRC/vendor/qemu" >&2
      exit 1
    fi
  done
fi

cd "$SRC"
export XDG_DATA_HOME="$LSM_ROOT/runtime"
export XDG_CACHE_HOME="$LSM_ROOT/cache"
export CARGO_INSTALL_ROOT="$LSM_ROOT/cache/cargo"
# Avoid hanging on interactive sudo prompts when run without a controlling tty.
if [ ! -t 0 ] && [ -z "${REIMS_INSTALL_SKIP_HOST_CHECKS:-}" ]; then
  export REIMS_INSTALL_SKIP_HOST_CHECKS=1
fi
scripts/install-ctl.sh --yes "$@"

echo "Linux Subsystem for macOS runtime installed under $LSM_ROOT"
echo "QEMU:      $LSM_ROOT/runtime/reims-ctl/qemu/current/bin/qemu-system-x86_64"
"$LSM_ROOT/cache/cargo/bin/reims-ctl" doctor || true
