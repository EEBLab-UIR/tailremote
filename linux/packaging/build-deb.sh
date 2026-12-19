#!/usr/bin/env bash
set -euo pipefail

usage() {
  cat <<'EOF'
Usage: bash linux/packaging/build-deb.sh [--version VERSION] [--build-dir DIR] [--output-dir DIR]

Builds a Debian package natively for the current amd64 or arm64 system.
No cross-compilation is performed.
EOF
}

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
version="${TAILREMOTE_VERSION:-2.2.0+eeblab1}"
build_dir="${TAILREMOTE_BUILD_DIR:-${repo_root}/build/deb}"
output_dir="${TAILREMOTE_OUTPUT_DIR:-${repo_root}/dist/deb}"

while (($#)); do
  case "$1" in
    --version) version="${2:?missing version}"; shift 2 ;;
    --build-dir) build_dir="${2:?missing build directory}"; shift 2 ;;
    --output-dir) output_dir="${2:?missing output directory}"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) printf 'Unknown argument: %s\n' "$1" >&2; usage >&2; exit 2 ;;
  esac
done

arch="$(dpkg --print-architecture)"
case "$arch" in
  amd64|arm64) ;;
  *) printf 'Unsupported Debian architecture: %s (supported build targets: amd64, arm64)\n' "$arch" >&2; exit 2 ;;
esac
case "$(uname -m):$arch" in
  x86_64:amd64|aarch64:arm64) ;;
  *) printf 'Build must run natively on the target architecture (uname -m=%s, dpkg architecture=%s). Cross builds are not supported.\n' "$(uname -m)" "$arch" >&2; exit 2 ;;
esac

for tool in cmake dpkg-deb dpkg-shlibdeps pkg-config; do
  command -v "$tool" >/dev/null || { printf 'Missing build tool: %s\n' "$tool" >&2; exit 1; }
done
for module in gio-unix-2.0 libpipewire-0.3 x264; do
  pkg-config --exists "$module" || { printf 'Missing development dependency: %s\n' "$module" >&2; exit 1; }
done
if ! dpkg --validate-version "$version" || [[ ! $version =~ ^[a-zA-Z0-9.+:~_-]+$ ]]; then
  printf 'Invalid package version: %s\n' "$version" >&2
  exit 2
fi

cmake -S "${repo_root}/linux" -B "$build_dir" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_SKIP_RPATH=ON \
  -DTAILREMOTE_VERSION="$version" \
  -DBUILD_TESTING=OFF
cmake --build "$build_dir" --parallel "${JOBS:-$(nproc)}"

stage="$(mktemp -d)"
trap 'rm -rf "$stage"' EXIT
root="${stage}/debian/tailremote"
install -d -m 0755 "${stage}/debian"
install -D -m 0755 "${build_dir}/tailremote" "${root}/usr/bin/tailremote"
install -d -m 0755 "${root}/usr/share/tailremote/web"
cp -a "${repo_root}/web/." "${root}/usr/share/tailremote/web/"
find "${root}/usr/share/tailremote/web" -type d -exec chmod 0755 {} +
find "${root}/usr/share/tailremote/web" -type f -exec chmod 0644 {} +
install -D -m 0644 "${repo_root}/docs/Linux-packaging.md" \
  "${root}/usr/share/doc/tailremote/Linux-packaging.md"
install -D -m 0644 "${repo_root}/docs/Linux-next.md" "${root}/usr/share/doc/tailremote/Linux-next.md"
install -D -m 0644 "${repo_root}/docs/X11.md" "${root}/usr/share/doc/tailremote/X11.md"
install -D -m 0644 "${repo_root}/LICENSE" "${root}/usr/share/doc/tailremote/copyright"
install -D -m 0644 "${repo_root}/THIRD_PARTY_LICENSES.md" "${root}/usr/share/doc/tailremote/THIRD_PARTY_LICENSES.md"
install -d -m 0755 "${root}/usr/share/doc/tailremote/examples"
install -m 0644 "${repo_root}/linux/packaging/tailremote-xvfb.service" \
  "${root}/usr/share/doc/tailremote/examples/"
install -m 0644 "${repo_root}/linux/packaging/tailremote-session.desktop" \
  "${root}/usr/share/doc/tailremote/examples/"
install -D -m 0755 "${repo_root}/linux/packaging/tailremote-headless-session.sh" \
  "${root}/usr/libexec/tailremote/headless-session"

cat >"${stage}/debian/control" <<'EOF'
Source: tailremote
Section: net
Priority: optional
Maintainer: TailRemote contributors
Standards-Version: 4.6.2

Package: tailremote
Architecture: any
Description: Browser-based remote desktop host
 Native Linux host for TailRemote browser sessions.
EOF
shlibs_output="$(cd "$stage" && dpkg-shlibdeps -O -e"${root}/usr/bin/tailremote")"
depends="$(printf '%s\n' "$shlibs_output" | sed -n 's/^shlibs:Depends=//p')"
if [[ -z "$depends" ]]; then
  printf 'dpkg-shlibdeps did not produce runtime dependencies:\n%s\n' "$shlibs_output" >&2
  exit 1
fi

control_dir="${root}/DEBIAN"
install -d -m 0755 "$control_dir"
cat >"${control_dir}/control" <<EOF
Package: tailremote
Version: ${version}
Section: net
Priority: optional
Architecture: ${arch}
Depends: ${depends}, curl, xclip, wl-clipboard
Recommends: libva2, libva-drm2, libgbm1, xdg-desktop-portal
Suggests: tailscale, xvfb, xauth, openbox, xterm, mesa-va-drivers, intel-media-va-driver
Maintainer: EEBLab-UIR <359311818+EEBLab-UIR@users.noreply.github.com>
Description: Browser-based remote desktop host
 Native Linux host for TailRemote browser sessions. Supports the display
 backends compiled into this build; NVIDIA encoding requires a compatible
 installed driver and is detected at runtime.
EOF

install -d -m 0755 "$output_dir"
package="${output_dir}/tailremote_${version}_${arch}.deb"
dpkg-deb --root-owner-group --build "$root" "$package" >/dev/null
printf 'Built %s\n' "$package"
