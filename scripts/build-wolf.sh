#!/bin/sh
# Cross-compile wolfSSL and wolfSSH for the PSP and install them into
# "$PSPDEV/psp", mirroring the manual steps documented in the README.
#
# Version selection:
#   WOLFSSL_REF   git ref (tag/branch) of wolfSSL to build   (default: v5.7.0-stable)
#   WOLFSSH_REF   git ref (tag/branch) of wolfSSH to build   (default: master)
#
# The wolfSSH README build uses the default branch; for reproducible release
# artifacts, pin WOLFSSH_REF to a stable tag (e.g. v1.4.20-stable).
#
# Intended for CI (see .github/actions/build) but works locally too, provided
# the pspdev toolchain (psp-gcc, psp-config, ...) is on PATH.
set -eu

WOLFSSL_REF="${WOLFSSL_REF:-v5.7.0-stable}"
WOLFSSH_REF="${WOLFSSH_REF:-master}"

: "${PSPDEV:?PSPDEV must point at the pspdev toolchain prefix}"
PREFIX="$PSPDEV/psp"

# Absolute path to the repository root (this script lives in scripts/).
REPO_ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"

# A previous (cached) build may already be installed; nothing to do then.
if [ -f "$PREFIX/lib/libwolfssl.a" ] && [ -f "$PREFIX/lib/libwolfssh.a" ]; then
	echo "wolfSSL and wolfSSH already present in $PREFIX; skipping build."
	exit 0
fi

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

jobs="$(nproc 2>/dev/null || echo 1)"

echo "==> Building wolfSSL ($WOLFSSL_REF)"
git clone --depth 1 --branch "$WOLFSSL_REF" \
	https://github.com/wolfSSL/wolfssl.git "$WORK/wolfssl"
cd "$WORK/wolfssl"
./autogen.sh
CPPFLAGS="-include $REPO_ROOT/include/wolfssl_psp_seed.h \
	-DCUSTOM_RAND_GENERATE_SEED=psp_ssh_generate_seed \
	-DWOLFSSL_USER_IO -DWOLFSSL_NO_SOCK -DNO_WRITEV" \
	CC=psp-gcc AR=psp-ar RANLIB=psp-ranlib ./configure \
	--host=psp --prefix="$PREFIX" \
	--enable-wolfssh --enable-static --disable-shared \
	--disable-examples --disable-crypttests
make -j"$jobs"
make install

echo "==> Building wolfSSH ($WOLFSSH_REF)"
git clone --depth 1 --branch "$WOLFSSH_REF" \
	https://github.com/wolfSSL/wolfssh.git "$WORK/wolfssh"
cd "$WORK/wolfssh"
./autogen.sh
CPPFLAGS="-DWOLFSSH_USER_IO" \
	CC=psp-gcc AR=psp-ar RANLIB=psp-ranlib ./configure \
	--host=psp --prefix="$PREFIX" \
	--with-wolfssl="$PREFIX" \
	--enable-server --disable-shared --enable-static \
	--enable-scp \
	--disable-client --disable-term --disable-examples
make -j"$jobs"
make install

echo "==> wolfSSL/wolfSSH installed into $PREFIX"
