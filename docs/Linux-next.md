# Extended Linux support

The EEBLab branch extends TailRemote's Linux host and uses its existing browser viewer, WebRTC transport and Tailscale networking. The branch is experimental and welcomes testing on additional desktops and hardware.

## Supported paths

| Host session | Capture and control | Encoding |
| --- | --- | --- |
| X11 (Ubuntu GNOME on Xorg, other XRandR sessions) | Native XRandR, MIT-SHM/XGetImage, XTest | NVENC, VA-API, x264 H.264 |
| wlroots compositor exposing screencopy | Native Wayland output discovery, existing screencopy and virtual input protocols | NVENC, VA-API, x264 H.264 with shared-memory capture |
| GNOME or KDE Wayland | ScreenCast and RemoteDesktop desktop portals, PipeWire shared-memory capture | NVENC, VA-API, x264 H.264 |
| Headless Linux server | Independent Xvfb desktop with optional Openbox | x264 H.264, supported hardware encoders if available |

Wayland compositor protocol availability varies. The portal path requires the active desktop's portal backend to implement both ScreenCast and RemoteDesktop. Hardware encoder availability depends on driver support and access to the GPU. H.264 allows CPU-only hosts to connect without a GPU; HEVC requires hardware support.

## Getting started

Build and run the host as your active graphical-session user following the [X11 setup](X11.md) or [Debian packaging](Linux-packaging.md) guide. The native Debian package build targets amd64 and arm64. To try a candidate alongside an existing installation, use a free loopback port and `--no-serve` to leave the existing Tailscale HTTPS proxy alone.

For a CPU-only test, launch the Linux host with `TAILREMOTE_ENCODER=x264` in its environment. The software H.264 path is bounded to 1920×1080 and 30 FPS, with dynamic bitrate adjustment. It uses CPU-accessible shared-memory frames. In ordinary operation the host probes hardware encoders first and can fall back to x264 when H.264 hardware initialization fails.

For GNOME and KDE Wayland, select the portal display in the browser, then approve the desktop sharing and remote control prompt on the host and select a monitor. Each new session needs consent. The current portal backend accepts one physical monitor, validates logical geometry before enabling absolute pointer input, and stops the stream if geometry or stream format changes or consent is revoked. Reconnect and approve a new session after changing fractional scaling. If a unique logical output cannot be determined, remote input remains disabled. Portal audio and clipboard sharing are disabled until they have their own authorization flow.

For a machine without a graphical login or a GPU, the Debian packaging guide includes an optional independent Xvfb service. It uses a dedicated user, an authenticated virtual X display, and a separate loopback port. The original physical desktop requires a logged-in graphical session.

## Validation

The earlier EEBLab deployment on Ubuntu 24.04 with GNOME on Xorg and NVIDIA hardware streamed at an operator-observed 60 FPS over Tailscale.

The extended branch was tested on Ubuntu 24.04 amd64 in an isolated Xvfb desktop:

- The Release build enabled both the desktop portal and libx264 features. All 21 CTest cases passed, including X11 capture and real NVIDIA NVENC encoding, software H.264 encoding, and mocked Wayland output discovery, portal consent, cancellation, fractional-scaling geometry and hybrid GPU selection. All 125 existing viewer JavaScript tests passed.
- The native Debian package was built, extracted and checked for shared-library dependencies. The extracted executable ran without an embedded development-library search path.
- The extracted host streamed H.264 to headless Chrome at 1280×720 with the forced x264 backend and a 30 FPS target. Chrome decoded 16 video frames during the smoke test, with successful page and asset loading. A browser binary input event moved the isolated X11 pointer to the expected coordinates, and the local CLI reported the CPU encoder.

The [native Ubuntu 24.04 GitHub Actions run](https://github.com/EEBLab-UIR/tailremote/actions/runs/50419490005) passed for both amd64 and arm64, including compilation, isolated X11 tests, Debian package build and extraction. Subsequent validation runs retain their tested packages as workflow artifacts.

Native GNOME/KDE portal interoperability, real multi-GPU selection, physical arm64 desktop and browser streaming, audio, clipboard and remote Tailscale playback of this revision require further platform testing. The 60 FPS observation applies to the earlier deployed X11 version.
