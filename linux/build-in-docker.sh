#!/usr/bin/env bash
# Volundex - build, selftest and package on Ubuntu 24.04 (noble, x86_64).
#
# Run from the repository root or from linux/:
#
#   bash linux/build-in-docker.sh
#
# By default this script starts an ubuntu:24.04 container with the repository
# mounted at /work, installs g++ / cmake / ninja-build / dpkg-dev, configures
# this directory's CMakeLists.txt into build-linux, builds `volundex`, runs
# `volundex --version` and `volundex selftest`, and writes
#
#   linux/dist/volundex_1.0.0_amd64.deb
#   linux/dist/volundex-1.0.0-linux-x86_64.tar.gz
#
# The same steps also run directly inside a prepared Ubuntu 24.04 environment
# (the GitHub Actions `linux` job does this):
#
#   bash linux/build-in-docker.sh --in-container
#   bash linux/build-in-docker.sh --in-container --install-deps
#
# Options:
#   --in-container   do the build here instead of starting Docker
#   --install-deps   apt-get install the build dependencies first
#   --skip-tests     build and package without --version / selftest
#   --package-only   package an already built build-linux/volundex
#   -h, --help       show this help
set -euo pipefail

IN_CONTAINER=0
INSTALL_DEPS=0
SKIP_TESTS=0
PACKAGE_ONLY=0

for arg in "$@"; do
    case "$arg" in
        --in-container) IN_CONTAINER=1 ;;
        --install-deps) INSTALL_DEPS=1 ;;
        --skip-tests)   SKIP_TESTS=1 ;;
        --package-only) PACKAGE_ONLY=1 ;;
        -h|--help)
            sed -n '2,25p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
            exit 0 ;;
        *)
            echo "build-in-docker.sh: unknown argument: $arg (try --help)" >&2
            exit 2 ;;
    esac
done

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

# ---------------------------------------------------------------- host -> docker
if [ "${IN_CONTAINER}" -eq 0 ]; then
    if ! command -v docker >/dev/null 2>&1; then
        echo "build-in-docker.sh: docker was not found on PATH." >&2
        echo "Install Docker, or run inside Ubuntu 24.04 with --in-container." >&2
        exit 1
    fi
    # Docker Desktop on Windows wants a C:/... path; Git Bash's /c/... is not
    # always translated for the docker CLI, so hand it the mixed form.
    MOUNT_ROOT="${ROOT}"
    if command -v cygpath >/dev/null 2>&1; then
        MOUNT_ROOT="$(cygpath -m "${ROOT}")"
    fi
    inner=(--in-container --install-deps)
    [ "${SKIP_TESTS}" -eq 1 ] && inner+=(--skip-tests)
    [ "${PACKAGE_ONLY}" -eq 1 ] && inner+=(--package-only)
    echo "==> docker run ubuntu:24.04 (${MOUNT_ROOT} -> /work)"
    exec docker run --rm \
        -v "${MOUNT_ROOT}:/work" \
        -w /work \
        -e DEBIAN_FRONTEND=noninteractive \
        ubuntu:24.04 \
        bash linux/build-in-docker.sh "${inner[@]}"
fi

cd "${ROOT}"

# ---------------------------------------------------------------- dependencies
if [ "${INSTALL_DEPS}" -eq 1 ]; then
    if [ "$(id -u)" -ne 0 ]; then
        echo "build-in-docker.sh: --install-deps needs root (run in the container)." >&2
        exit 1
    fi
    export DEBIAN_FRONTEND=noninteractive
    echo "==> apt-get install g++ cmake ninja-build dpkg-dev"
    apt-get update -qq
    apt-get install -y -qq --no-install-recommends g++ cmake ninja-build dpkg-dev >/dev/null
fi

for tool in cmake ninja g++ dpkg-deb gzip tar sha256sum; do
    command -v "${tool}" >/dev/null 2>&1 || {
        echo "build-in-docker.sh: missing ${tool}; rerun with --install-deps" >&2
        exit 1
    }
done

# ---------------------------------------------------------------- version
# src/volundex_version.h is the single source of truth (same header the Windows
# build reads). Package names, DEBIAN/control and the binary banner all follow.
VERSION="$(sed -n 's/^#define[[:space:]]*VOLUNDEX_VERSION_MAJOR[[:space:]]*\([0-9][0-9]*\).*/\1/p' src/volundex_version.h)"
VERSION_MINOR="$(sed -n 's/^#define[[:space:]]*VOLUNDEX_VERSION_MINOR[[:space:]]*\([0-9][0-9]*\).*/\1/p' src/volundex_version.h)"
VERSION_PATCH="$(sed -n 's/^#define[[:space:]]*VOLUNDEX_VERSION_PATCH[[:space:]]*\([0-9][0-9]*\).*/\1/p' src/volundex_version.h)"
if [ -z "${VERSION}" ] || [ -z "${VERSION_MINOR}" ] || [ -z "${VERSION_PATCH}" ]; then
    echo "build-in-docker.sh: cannot read VOLUNDEX_VERSION_{MAJOR,MINOR,PATCH} from src/volundex_version.h" >&2
    exit 1
fi
VERSION="${VERSION}.${VERSION_MINOR}.${VERSION_PATCH}"
BUILD_DIR="build-linux"
DIST_DIR="linux/dist"
echo "==> Volundex ${VERSION}"

# ---------------------------------------------------------------- build
if [ "${PACKAGE_ONLY}" -eq 0 ]; then
    cmake -S linux -B "${BUILD_DIR}" -G Ninja -DCMAKE_BUILD_TYPE=Release
    cmake --build "${BUILD_DIR}" --parallel

    if [ ! -x "${BUILD_DIR}/volundex" ]; then
        echo "build-in-docker.sh: ${BUILD_DIR}/volundex was not produced" >&2
        exit 1
    fi

    if [ "${SKIP_TESTS}" -eq 0 ]; then
        echo "==> ${BUILD_DIR}/volundex --version"
        BANNER="$("./${BUILD_DIR}/volundex" --version)"
        printf '%s\n' "${BANNER}"
        if ! printf '%s\n' "${BANNER}" | grep -qx "Volundex ${VERSION}"; then
            echo "build-in-docker.sh: --version did not print 'Volundex ${VERSION}'" >&2
            exit 1
        fi

        echo "==> ${BUILD_DIR}/volundex selftest"
        set +e
        "./${BUILD_DIR}/volundex" selftest > "${BUILD_DIR}/selftest.log" 2>&1
        rc=$?
        set -e
        passed="$(grep -c '^PASS ' "${BUILD_DIR}/selftest.log" || true)"
        failed="$(grep -c '^FAIL ' "${BUILD_DIR}/selftest.log" || true)"
        echo "    ${passed} passed, ${failed} failed, exit ${rc}; log: ${BUILD_DIR}/selftest.log"
        tail -n 3 "${BUILD_DIR}/selftest.log" || true
        if [ "${rc}" -ne 0 ] || [ "${failed}" -ne 0 ]; then
            grep -n '^FAIL ' "${BUILD_DIR}/selftest.log" | head -n 40 >&2 || true
            echo "build-in-docker.sh: selftest failed (exit ${rc}, ${failed} FAIL)" >&2
            exit 1
        fi
        if ! grep -q 'ALL TESTS PASSED' "${BUILD_DIR}/selftest.log"; then
            echo "build-in-docker.sh: selftest exited 0 but did not report ALL TESTS PASSED" >&2
            exit 1
        fi
    fi
fi

if [ ! -x "${BUILD_DIR}/volundex" ]; then
    echo "build-in-docker.sh: ${BUILD_DIR}/volundex is missing; run without --package-only first" >&2
    exit 1
fi

# ---------------------------------------------------------------- package
rm -rf "${BUILD_DIR}/deb" "${BUILD_DIR}/tar"
mkdir -p "${BUILD_DIR}/deb" "${BUILD_DIR}/tar" "${DIST_DIR}"

STAGE="${BUILD_DIR}/deb/volundex_${VERSION}_amd64"
DEBIAN_DIR="${STAGE}/DEBIAN"
DOC_DIR="${STAGE}/usr/share/doc/volundex"
install -d "${DEBIAN_DIR}" "${STAGE}/usr/bin" "${DOC_DIR}" \
    "${STAGE}/usr/lib/systemd/system" "${STAGE}/usr/share/man/man1"

install -m 0755 "${BUILD_DIR}/volundex" "${STAGE}/usr/bin/volundex"
install -m 0644 linux/packaging/copyright "${DOC_DIR}/copyright"
install -m 0644 linux/packaging/volundex.1 "${STAGE}/usr/share/man/man1/volundex.1"
install -m 0644 linux/packaging/volundex.service \
    "${STAGE}/usr/lib/systemd/system/volundex.service"
gzip -9n -c linux/packaging/changelog > "${DOC_DIR}/changelog.gz"
chmod 0644 "${DOC_DIR}/changelog.gz"

# Installed-Size is the unpacked size in KiB. dpkg-deb does not add it for
# `--build`, so write it into DEBIAN/control. Counted the way dpkg-gencontrol
# does (each file rounded up to 1 KiB, 1 KiB per directory): `du` reports disk
# blocks, so the same files gave another package hash on another file system.
INSTALLED_SIZE="$(find "${STAGE}/usr" -printf '%y %s\n' |
    awk '$1 == "f" { n += int(($2 + 1023) / 1024); next } { n += 1 } END { print n }')"
sed -e "s/^Version: .*/Version: ${VERSION}/" \
    -e "s/^Installed-Size: .*/Installed-Size: ${INSTALLED_SIZE}/" \
    linux/packaging/control > "${DEBIAN_DIR}/control"
chmod 0644 "${DEBIAN_DIR}/control"

# Reproducible package: dpkg-deb clamps the member mtimes to
# SOURCE_DATE_EPOCH when it is set (and the staged files are stamped to the
# same second), so the .deb hash depends only on the staged bytes.
MTIME="$(stat -c %Y src/volundex_version.h)"
export SOURCE_DATE_EPOCH="${MTIME}"
find "${STAGE}" -exec touch -h -d "@${MTIME}" {} +

echo "==> dpkg-deb --root-owner-group -Zxz --build"
DPKG_DEB_LOG="$(dpkg-deb --root-owner-group -Zxz --build "${STAGE}" \
    "${DIST_DIR}/volundex_${VERSION}_amd64.deb" 2>&1)"
printf '%s\n' "${DPKG_DEB_LOG}"

# Tarball: same binary plus the licence and the README. Sorted entries,
# owner 0:0 and a fixed mtime (the version header's) for a reproducible file.
# docs/LINUX.md is not inside: it quotes this tarball's own size and SHA-256,
# which cannot be stable while the quoted file is part of the archive.
TAR_NAME="volundex-${VERSION}-linux-x86_64"
TAR_ROOT="${BUILD_DIR}/tar/${TAR_NAME}"
install -d "${TAR_ROOT}"
install -m 0755 "${BUILD_DIR}/volundex" "${TAR_ROOT}/volundex"
install -m 0644 LICENSE "${TAR_ROOT}/LICENSE"
install -m 0644 NOTICE "${TAR_ROOT}/NOTICE"
install -m 0644 README.md "${TAR_ROOT}/README.md"
MTIME="$(stat -c %Y src/volundex_version.h)"
( cd "${BUILD_DIR}/tar" && tar --sort=name --owner=0 --group=0 --numeric-owner \
      --mtime="@${MTIME}" -cf - "${TAR_NAME}" ) | gzip -9n \
    > "${DIST_DIR}/${TAR_NAME}.tar.gz"

echo
echo "==> artefacts in ${DIST_DIR}/"
ls -l "${DIST_DIR}/volundex_${VERSION}_amd64.deb" "${DIST_DIR}/${TAR_NAME}.tar.gz"
sha256sum "${DIST_DIR}/volundex_${VERSION}_amd64.deb" "${DIST_DIR}/${TAR_NAME}.tar.gz"
