#!/usr/bin/env bash
# author: Walter Linhares
# created: 2027-01-01
# modified: 2027-01-01

# build and stage a release inside the manylinux image, so that the binary runs
# on any distribution with the image's glibc or newer.
# usage: build-release.sh STAGE OWNER
set -euo pipefail

stage="$1"
owner="$2"

# the workspace belongs to the hosted runner, which tests and packages the result.
trap 'chown -R "$owner" build dist subprojects' EXIT
mkdir -p build dist

# skip unused repositories and leave mirrors that are too slow.
dnf_args=(-y '--disablerepo=*' --enablerepo=baseos,appstream
    --setopt=timeout=15 --setopt=minrate=200k)
dnf "${dnf_args[@]}" module enable ruby:3.3
dnf "${dnf_args[@]}" install bison python3.12 ruby rubygem-rake
# the build records this path for its tests, which run later on the hosted runner.
ln -sf python3.12 /usr/bin/python3

/usr/bin/python3 -m venv /opt/meson
/opt/meson/bin/pip install --disable-pip-version-check \
    "meson==${MESON_VERSION}" "ninja==${NINJA_VERSION}"
export NINJA=/opt/meson/bin/ninja
export PATH="/usr/bin:${PATH}"
export CC=/opt/rh/gcc-toolset-14/root/usr/bin/gcc

"$CC" --version
/opt/meson/bin/meson setup build --buildtype=release --prefix=/usr -Dstrip=true
/opt/meson/bin/meson compile -C build
# the source gates need this compiler; the other tests run on the hosted runner.
/opt/meson/bin/meson test -C build --no-rebuild --print-errorlogs --suite gates
/opt/meson/bin/meson install -C build --no-rebuild --destdir "${PWD}/${stage}"
