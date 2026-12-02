#!/usr/bin/env bash
# Local install helper for the CMake build iteration loop.

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
if [[ -z "${BUILD_DIR:-}" ]]; then
  if [[ -d "$REPO_ROOT/build" ]]; then
    BUILD_DIR="$REPO_ROOT/build"
  else
    BUILD_DIR="$REPO_ROOT/cmake-build-debug"
  fi
fi
TARGET="${TARGET:-/usr/bin/apollo}"
SERVICE="apollo.service"

do_build=0
no_restart=0
for arg in "$@"; do
  case "$arg" in
    --build)      do_build=1 ;;
    --no-restart) no_restart=1 ;;
    -h|--help)
      echo "usage: $(basename "$0") [--build] [--no-restart]"
      exit 0
      ;;
    *) echo "unknown argument: $arg" >&2; exit 2 ;;
  esac
done

if (( do_build )); then
  echo "==> Building sunshine"
  cmake --build "$BUILD_DIR" --target sunshine -j"$(nproc)"
fi

BINARY="$BUILD_DIR/sunshine"
if [[ ! -e "$BINARY" ]]; then
  echo "!! no binary at $BINARY (pass --build, or set BUILD_DIR)" >&2
  exit 1
fi

echo "==> Stopping $SERVICE"
systemctl --user stop "$SERVICE" 2>/dev/null || true

echo "==> Installing $BINARY -> $TARGET"
sudo install -Dm755 "$BINARY" "$TARGET"

echo "==> Applying capabilities"
sudo setcap cap_sys_admin+p "$TARGET"

got="$(getcap "$TARGET" 2>/dev/null || true)"
if [[ "$got" != *cap_sys_admin* ]]; then
  echo "!! setcap did not stick on $TARGET (got: '${got:-none}')" >&2
  exit 1
fi
echo "   verified: $got"

if (( no_restart )); then
  echo "==> Skipping restart (--no-restart); start it with:"
  echo "    systemctl --user start $SERVICE"
else
  echo "==> Restarting $SERVICE"
  systemctl --user reset-failed "$SERVICE" 2>/dev/null || true
  systemctl --user restart "$SERVICE"
fi

echo "==> Done"
