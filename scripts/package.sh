#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
VERSION="${1:-}"
if [[ -z "$VERSION" ]]; then
  VERSION="$(sed -n 's/^project(Eir VERSION \([0-9][0-9.]*\).*/\1/p' "$ROOT/CMakeLists.txt")"
fi
if [[ ! "$VERSION" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
  echo "usage: $0 <version>" >&2
  exit 2
fi

BUILD_DIR="${BUILD_DIR:-$ROOT/build-release}"
DIST_DIR="${DIST_DIR:-$ROOT/dist}"
ARCH="$(uname -m)"
NAME="eir-${VERSION}-linux-${ARCH}"
PREFIX="$DIST_DIR/$NAME"

echo "== configure $NAME =="
cmake -S "$ROOT" -B "$BUILD_DIR" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="$PREFIX"

echo "== build =="
cmake --build "$BUILD_DIR" --parallel "$(nproc)"

echo "== test =="
ctest --test-dir "$BUILD_DIR" --output-on-failure
"$ROOT/tests/run_tests.sh" "$BUILD_DIR/eir" "$ROOT/examples"

echo "== install staging =="
rm -rf "$PREFIX"
cmake --install "$BUILD_DIR"

echo "== installed smoke test =="
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
(
  cd "$TMP"
  "$PREFIX/bin/eir" run "$ROOT/examples/hello.eir" >/dev/null
)

echo "== package =="
mkdir -p "$DIST_DIR"
rm -f "$DIST_DIR/$NAME.tar.gz"
tar --owner=0 --group=0 --numeric-owner \
  -C "$DIST_DIR" -czf "$DIST_DIR/$NAME.tar.gz" "$NAME"
(
  cd "$DIST_DIR"
  sha256sum "$NAME.tar.gz" > SHA256SUMS
)

echo
echo "created:"
ls -lh "$DIST_DIR/$NAME.tar.gz" "$DIST_DIR/SHA256SUMS"
