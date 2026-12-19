# Native Linux Debian packages

`linux/packaging/build-deb.sh` builds a `.deb` for the machine on which it runs. It accepts native `amd64` and `arm64` Debian architectures and deliberately rejects cross-builds. The [Linux fork validation workflow](https://github.com/EEBLab-UIR/tailremote/actions/workflows/linux-fork-ci.yml) builds and tests packages on native Ubuntu 24.04 amd64 and arm64 runners and retains the resulting `.deb` files as downloadable build artifacts.

## Build requirements

On Ubuntu or Debian, install the normal compiler/build tools and development files used by this source tree:

```sh
sudo apt install build-essential cmake pkg-config dpkg-dev \
  libssl-dev libwayland-dev wayland-protocols libx11-dev libxext-dev \
  libxrandr-dev libxtst-dev libxi-dev libxfixes-dev \
  libpipewire-0.3-dev libglib2.0-dev libx264-dev
```

PipeWire, GLib/GIO and x264 development files are required by this package build for the portal, audio and software encoding backends. NVENC is loaded dynamically and requires a compatible installed NVIDIA driver and runtime. The package does not install or change graphics drivers.

The package script uses CMake's native compiler, builds the `tailremote` target in Release mode, derives runtime shared-library dependencies with `dpkg-shlibdeps`, stages the executable and web assets, and writes the `.deb` under `dist/deb/` by default.

```sh
bash linux/packaging/build-deb.sh --version 2.2.0+eeblab1
dpkg-deb --info dist/deb/tailremote_2.2.0+eeblab1_amd64.deb
dpkg-deb --contents dist/deb/tailremote_2.2.0+eeblab1_amd64.deb
```

Override `TAILREMOTE_BUILD_DIR`, `TAILREMOTE_OUTPUT_DIR`, or `JOBS`, or pass `--build-dir` and `--output-dir`. The build script does not install the package or start a service. Install with `sudo apt install ./dist/deb/tailremote_VERSION_ARCH.deb` when you choose to deploy it.

The default fork package version includes `+eeblab`. It suppresses the upstream Arch release update prompt so the fork's Linux backends are kept when upgrading. Check this fork for new packages and build its updated source explicitly.

## Graphical sessions (GNOME, KDE, and XDG autostart)

TailRemote must run as the logged-in desktop user to access that user's display, input devices, clipboard, and PipeWire session. Do not run the normal physical desktop host as root or as a boot-time system service. The web server's local HTTP listener is loopback-bound in its default mode. The example commands below pass `--no-serve`, so they do not configure a Tailscale Serve endpoint. If you choose to enable TailRemote's existing Tailscale Serve behavior, review `tailscale serve status` afterward and verify the endpoint is shared only through your intended tailnet policy.

For a foreground check, open a terminal in the graphical session and run:

```sh
tailremote up --port 7442 --web-dir /usr/share/tailremote/web --no-serve
```

For login startup, copy the example into your own XDG autostart directory. It launches in the desktop environment and therefore inherits the active session's `DISPLAY`/`XAUTHORITY` or Wayland socket, runtime directory, and D-Bus address. It is not enabled by package installation.

```sh
mkdir -p ~/.config/autostart
cp /usr/share/doc/tailremote/examples/tailremote-session.desktop \
  ~/.config/autostart/tailremote.desktop
```

Remove that file to disable login startup. The process runs as the logged-in user; desktop session managers normally stop it at logout, but confirm behavior on your desktop. This autostart does not add crash restart behavior. The package does not configure GDM, enable automatic login, or create a system service for the physical desktop. On GNOME Wayland and KDE Wayland, screen-capture/input availability depends on the backend and compositor support compiled into that build; use the supported desktop session and verify it with `tailremote status`.

## Optional isolated Xvfb desktop

An example system service is installed as documentation at `/usr/share/doc/tailremote/examples/tailremote-xvfb.service`. It is disabled and not installed into systemd's unit search path. It demonstrates an independent virtual X display using Xvfb, under a dedicated unprivileged account, with TCP disabled on Xvfb and TailRemote's `--no-serve` option. This is a separate virtual desktop; it cannot show or control the physical GNOME/KDE session or the graphical login screen.

To use it, first install the optional `xvfb` and `xauth` packages and create the dedicated system account:

```sh
sudo apt install xvfb xauth openbox xterm
sudo useradd --system --no-create-home --home-dir /var/lib/tailremote-headless \
  --shell /usr/sbin/nologin tailremote-headless
sudo install -m 0644 \
  /usr/share/doc/tailremote/examples/tailremote-xvfb.service \
  /etc/systemd/system/tailremote-xvfb.service
sudo systemctl daemon-reload
sudo systemctl enable --now tailremote-xvfb.service
```

Review the unit before enabling it. `StateDirectory=` creates a private writable state directory at service start. The headless host listens on loopback port `17442`, leaving `7442` available for the physical desktop. The launcher starts Openbox and an X terminal when they are installed. The service does not publish a Tailscale Serve endpoint or open firewall ports. Configure and verify a tailnet-only Serve route separately if you need remote access, and restrict it to authorized users.

The Xvfb mode provides a separate virtual X desktop. Resolution is fixed by the example's Xvfb arguments and can be changed by editing the unit. Hardware encoding requires driver access for the dedicated account. The x264 encoder supports CPU-only virtual desktop use.

## Package limits and verification

The build script has an architecture allowlist and native-machine check, but package generation alone does not establish runtime support on every distribution or GPU. Test the generated package on the target Ubuntu/Debian release, architecture, desktop backend, and hardware. ARM64 capability depends on the available GPU/driver and installed NVENC-compatible runtime; this repository build does not imply that all ARM64 systems have hardware encoding.

Package validation without root:

```sh
dpkg-deb --info dist/deb/tailremote_VERSION_ARCH.deb
dpkg-deb --contents dist/deb/tailremote_VERSION_ARCH.deb
mkdir -p /tmp/tailremote-package-check
dpkg-deb --extract dist/deb/tailremote_VERSION_ARCH.deb /tmp/tailremote-package-check
```
