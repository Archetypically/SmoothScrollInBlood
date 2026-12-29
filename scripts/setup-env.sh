#!/usr/bin/env bash
# Idempotent, non-interactive environment setup for SmoothScrollInBlood.
# Installs pinned Blood 0.0.26 and Task v3.55.0 (plus clang if missing on Debian/Ubuntu).
set -euo pipefail

BLOOD_VERSION="0.0.26"
BLOOD_SHA_LINUX_X64="48d8559540831112ae35d5699db990eec5176566eee8e3ac29505fd34e62c1e6"
BLOOD_SHA_LINUX_ARM64="5dfb7513c951b806aa32caf6c2bfedefd07e509571634624f5f27062ad219870"
BLOOD_SHA_MACOS_ARM64="d057a989731a975d68da322a5cee546b72dff5a0553ae9a7df0bf3cdbe2bf028"

TASK_VERSION="3.55.0"
TASK_SHA_LINUX_AMD64="82ed42072d958476ee5da1619366bcc6bff06cc567eb1403e83be3b03a21dd03"
TASK_SHA_LINUX_ARM64="6dadcfe592c04b1ac4cbb3175cf4388a61e01359ce699164a2ddf441a50d36db"
TASK_SHA_DARWIN_ARM64="d6629cdfda5a490e4290e8cba9641c12fe50c7a821689462fc76a1b83ade4c82"

# Detect platform
PLATFORM="$(uname -sm)"
case "$PLATFORM" in
  "Linux x86_64")
    BLOOD_HOST="linux-x86_64"
    BLOOD_SHA="$BLOOD_SHA_LINUX_X64"
    TASK_ARCHIVE="task_linux_amd64.tar.gz"
    TASK_SHA="$TASK_SHA_LINUX_AMD64"
    ;;
  "Linux aarch64"|"Linux arm64")
    BLOOD_HOST="linux-arm64"
    BLOOD_SHA="$BLOOD_SHA_LINUX_ARM64"
    TASK_ARCHIVE="task_linux_arm64.tar.gz"
    TASK_SHA="$TASK_SHA_LINUX_ARM64"
    ;;
  "Darwin arm64")
    BLOOD_HOST="macos-arm64"
    BLOOD_SHA="$BLOOD_SHA_MACOS_ARM64"
    TASK_ARCHIVE="task_darwin_arm64.tar.gz"
    TASK_SHA="$TASK_SHA_DARWIN_ARM64"
    ;;
  *)
    echo "setup-env.sh: unsupported platform '$PLATFORM'" >&2
    exit 1
    ;;
esac

verify_sha256() {
  local expected="$1"
  local file="$2"
  if command -v sha256sum >/dev/null 2>&1; then
    printf '%s  %s\n' "$expected" "$file" | sha256sum -c -
  elif command -v shasum >/dev/null 2>&1; then
    printf '%s  %s\n' "$expected" "$file" | shasum -a 256 -c -
  else
    echo "setup-env.sh: neither sha256sum nor shasum found" >&2
    exit 1
  fi
}

download_release_asset() {
  local repo="$1"
  local tag="$2"
  local asset="$3"
  local dest="$4"
  local url="https://github.com/$repo/releases/download/$tag/$asset"
  if curl -fsSL --retry 3 --retry-delay 2 "$url" -o "$dest"; then
    return 0
  fi
  if command -v gh >/dev/null 2>&1; then
    local dir base
    dir="$(dirname "$dest")"
    base="$(basename "$dest")"
    gh release download "$tag" -R "$repo" -p "$asset" -D "$dir" --clobber
    if [ "$dir/$asset" != "$dest" ] && [ -f "$dir/$asset" ]; then
      mv "$dir/$asset" "$dest"
    fi
    [ -f "$dest" ] && return 0
  fi
  echo "setup-env.sh: failed to download $repo@$tag asset $asset" >&2
  return 1
}

# Ensure clang (16+) is available
if ! command -v clang >/dev/null 2>&1; then
  if command -v apt-get >/dev/null 2>&1; then
    echo "setup-env.sh: installing clang via apt-get..."
    sudo DEBIAN_FRONTEND=noninteractive apt-get update
    sudo DEBIAN_FRONTEND=noninteractive apt-get install -y clang
  else
    echo "setup-env.sh: clang is required (version 16+). Please install clang." >&2
    exit 1
  fi
fi

# Temp dir cleanup helper (Blood's std-store contains read-only dirs)
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/ssb-setup.XXXXXX")"
cleanup() {
  chmod -R u+w "$TMP_DIR" 2>/dev/null || true
  rm -rf "$TMP_DIR"
}
trap cleanup EXIT

# Install Blood 0.0.26 into $HOME/.blood
BLOOD_ROOT="$HOME/.blood"
BLOOD_TC_DIR="$BLOOD_ROOT/toolchains/v$BLOOD_VERSION"
mkdir -p "$BLOOD_ROOT/toolchains" "$BLOOD_ROOT/bin"

if [ -x "$BLOOD_TC_DIR/blood" ] && [ -s "$BLOOD_TC_DIR/std-store/sysroot.k2" ]; then
  echo "setup-env.sh: Blood $BLOOD_VERSION already installed at $BLOOD_TC_DIR"
else
  BLOOD_ARCHIVE="blood-$BLOOD_VERSION-$BLOOD_HOST.tar.gz"
  echo "setup-env.sh: installing Blood $BLOOD_VERSION ($BLOOD_HOST)..."
  download_release_asset "anomalyco/blood" "v$BLOOD_VERSION" "$BLOOD_ARCHIVE" "$TMP_DIR/$BLOOD_ARCHIVE"
  verify_sha256 "$BLOOD_SHA" "$TMP_DIR/$BLOOD_ARCHIVE"

  STAGE_DIR="$BLOOD_ROOT/toolchains/.install-$BLOOD_VERSION.$$"
  chmod -R u+w "$STAGE_DIR" 2>/dev/null || true
  rm -rf "$STAGE_DIR"
  mkdir -p "$STAGE_DIR"
  tar -xzf "$TMP_DIR/$BLOOD_ARCHIVE" -C "$STAGE_DIR"

  if [ ! -x "$STAGE_DIR/blood" ] || [ ! -s "$STAGE_DIR/std-store/sysroot.k2" ]; then
    chmod -R u+w "$STAGE_DIR" 2>/dev/null || true
    rm -rf "$STAGE_DIR"
    echo "setup-env.sh: extracted Blood archive is missing blood binary or std-store/sysroot.k2" >&2
    exit 1
  fi

  if [ -e "$BLOOD_TC_DIR" ]; then
    chmod -R u+w "$BLOOD_TC_DIR" 2>/dev/null || true
    rm -rf "$BLOOD_TC_DIR"
  fi
  mv "$STAGE_DIR" "$BLOOD_TC_DIR"
  echo "setup-env.sh: installed Blood $BLOOD_VERSION to $BLOOD_TC_DIR"
fi

ln -sfn "toolchains/v$BLOOD_VERSION" "$BLOOD_ROOT/default"
ln -sfn "../default/blood" "$BLOOD_ROOT/bin/blood"

# Install Task v3.55.0 into $HOME/.local/bin/task
LOCAL_BIN="$HOME/.local/bin"
TASK_BIN="$LOCAL_BIN/task"
mkdir -p "$LOCAL_BIN"

CURRENT_TASK_VER=""
if [ -x "$TASK_BIN" ]; then
  CURRENT_TASK_VER="$("$TASK_BIN" --version 2>/dev/null || true)"
fi

if [ "$CURRENT_TASK_VER" = "$TASK_VERSION" ] || [ "$CURRENT_TASK_VER" = "v$TASK_VERSION" ] || [[ "$CURRENT_TASK_VER" == *"$TASK_VERSION"* ]]; then
  echo "setup-env.sh: Task $TASK_VERSION already installed at $TASK_BIN"
else
  echo "setup-env.sh: installing Task $TASK_VERSION ($TASK_ARCHIVE)..."
  download_release_asset "go-task/task" "v$TASK_VERSION" "$TASK_ARCHIVE" "$TMP_DIR/$TASK_ARCHIVE"
  verify_sha256 "$TASK_SHA" "$TMP_DIR/$TASK_ARCHIVE"

  mkdir -p "$TMP_DIR/task"
  tar -xzf "$TMP_DIR/$TASK_ARCHIVE" -C "$TMP_DIR/task"
  if [ ! -f "$TMP_DIR/task/task" ]; then
    echo "setup-env.sh: extracted Task archive is missing task binary" >&2
    exit 1
  fi
  mv -f "$TMP_DIR/task/task" "$TASK_BIN"
  chmod +x "$TASK_BIN"
  echo "setup-env.sh: installed Task $TASK_VERSION to $TASK_BIN"
fi

# Persist PATH in ~/.bashrc idempotently
PATH_LINE='export PATH="$HOME/.blood/bin:$HOME/.local/bin:$PATH"'
touch "$HOME/.bashrc"
grep -qxF "$PATH_LINE" "$HOME/.bashrc" || echo "$PATH_LINE" >> "$HOME/.bashrc"

export PATH="$HOME/.blood/bin:$HOME/.local/bin:$PATH"

echo "setup-env.sh: verifying installed toolchain..."
blood --version
task --version
clang --version | head -n 1
