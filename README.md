# PS3 Eye webcam on Macs (Apple Silicon and Intel)

Use a Sony **PlayStation 3 Eye** camera as a webcam in FaceTime, Zoom, Teams, Chrome and any other macOS app. No kernel extension, no SIP changes and no paid Apple Developer account.

- 640×480 at up to 75 fps, or 320×240 at up to 187 fps
- Auto exposure, gain and white balance
- Userspace driver built on [libusb](https://libusb.info). No root needed.
- Appears to apps as **"OBS Virtual Camera"**, via the free [OBS Studio](https://obsproject.com) camera extension
- One small C file

Tested on:
- MacBook Pro M1, macOS 27.2, OBS 33.0.1
- Intel Mac Pro (2019, MacPro7,1, 8-core i9), macOS 15.0, OBS 32.2.2, Homebrew libusb 1.0.30: builds without warnings, `make test` passes, 640×480 at 29.8 fps with 0 dropped frames through two chained USB 2.0 hubs, and in daily use as a FaceTime/QuickTime webcam via the LaunchAgent below.

## Requirements

- A Mac with Apple Silicon or an Intel CPU (both tested, see above)
- [Homebrew](https://brew.sh)
- Xcode Command Line Tools: `xcode-select --install`
- A PS3 Eye camera (USB ID `1415:2000`)

## Install

```bash
brew install libusb
brew install --cask obs
git clone https://github.com/fothot2/ps3eye-mac-webcam.git
cd ps3eye-mac-webcam
make && make test
```

**One-time OBS setup:**
1. Open OBS and click **Start Virtual Camera**.
2. When macOS asks, allow the system extension in **System Settings → General → Login Items & Extensions → Camera Extensions**.
3. Quit OBS. It doesn't need to be running afterwards.

## Use it as a webcam

```bash
./capture --vcam
```

Leave this running, then choose **OBS Virtual Camera** as the camera in your app. Every 2 seconds it prints a status line:

```
frames 299  sent 299  queue-full 0  queued 0
```

Press `Ctrl-C` to stop. The virtual camera then goes back to OBS's placeholder image.

## Start automatically at login (optional)

`launchd/ps3eye-vcam.plist` runs `capture --vcam` in the background at login and restarts it if it exits; if the camera is unplugged it retries every 30 seconds. Errors go to `vcam-error.log` in this folder. Install it from the repository folder:

```bash
sed "s#REPO_DIR#$PWD#g" launchd/ps3eye-vcam.plist > ~/Library/LaunchAgents/local.ps3eye.vcam.plist
launchctl bootstrap gui/$(id -u) ~/Library/LaunchAgents/local.ps3eye.vcam.plist
```

| Task | Command |
|---|---|
| Restart | `launchctl kickstart -k gui/$(id -u)/local.ps3eye.vcam` |
| Stop until next login | `launchctl bootout gui/$(id -u)/local.ps3eye.vcam` |
| Remove | stop it, then `rm ~/Library/LaunchAgents/local.ps3eye.vcam.plist` |

While the agent runs, don't start `./capture` by hand: only one process can claim the camera (`LIBUSB_ERROR_ACCESS`). The camera's LED stays on while the agent runs.

## Resolution and frame rate

Add these options to any command:

| Option | Effect |
|---|---|
| *(none)* | 640×480 at 30 fps |
| `--fps N` | Frame rate. The closest supported rate at or below `N` is used, and printed at start-up. |
| `--qvga` | 320×240 instead of 640×480 |

Supported rates:
- **640×480:** 2, 3, 5, 8, 10, 15, 20, 25, 30, 40, 50, 60, 75 fps
- **320×240:** 2, 3, 5, 7, 10, 12, 15, 17, 30, 37, 40, 50, 60, 75, 90, 100, 125, 137, 150, 187 fps

Examples: `./capture --fps 60 --vcam`, `./capture --qvga --fps 187 --vcam`.

Higher frame rates mean shorter exposures, so the picture gets darker and noisier in dim rooms. For video calls, 30 or 60 fps at 640×480 looks best. OBS Virtual Camera advertises 60 fps to apps, but it forwards faster streams too: in testing, an app received about 175 fps from `--qvga --fps 187`.

## Other commands

| Command | What it does |
|---|---|
| `./capture 5 frame.ppm` | Stream for 5 seconds, print the measured fps and save the last frame. View it with `sips -s format png frame.ppm --out frame.png`. |
| `./capture --selftest` (or `make test`) | Check the USB packet parser at both resolutions. No camera needed. |
| `make vcam_probe && ./vcam_probe` | Read "OBS Virtual Camera" like an app does and report what it receives (troubleshooting). |

## Troubleshooting

| Problem | Fix |
|---|---|
| `PS3 Eye not found` | Replug the camera. Check that it shows up: `system_profiler SPUSBDataType \| grep -A3 -i omnivision` |
| `claim interface 0: LIBUSB_ERROR_ACCESS` | Another `capture` is already running. Stop it first. |
| `OBS Virtual Camera not found` | Do the one-time OBS setup above. Check with `systemextensionsctl list \| grep -i obs` |
| The app shows the OBS logo | `capture --vcam` isn't running. |
| The app shows black | Make sure `sent` is going up in the status line. Restart the app so it reconnects. Check the app's camera permission in **System Settings → Privacy & Security → Camera**. |

## Limitations

- The camera appears as "OBS Virtual Camera", and that name can't be changed without our own signed Camera Extension, which needs a paid Apple Developer account.
- `capture --vcam` must stay running in a terminal while you use the camera.
- Settings such as exposure and white balance are automatic. There are no manual controls yet.
- The 4-microphone array isn't handled here. macOS already supports it as a USB audio device.

## How it works

The short version: `capture` talks to the camera's OV534 bridge chip over libusb, reassembles frames from the USB stream, converts the raw sensor data to colour, and pushes the frames into OBS's virtual camera through public CoreMediaIO APIs.

See [docs/how-it-works.md](docs/how-it-works.md) for the protocol, the virtual-camera mechanism, and the pitfalls hit along the way.

## Credits

This project builds on the work of others:

- **[Madalin Tatarciuc](https://github.com/madalintat)** started this repository ([madalintat/PS3Eye-Driver-MacOS-Silicon](https://github.com/madalintat/PS3Eye-Driver-MacOS-Silicon)) and wrote the blog post [Building a camera driver from scratch](https://cetusian.com/projects/ps3eye_driver). **James Reynolds** contributed the generic libusb paths.
- **Linux gspca `ov534` driver** authors, whose code is the source of the camera protocol and register tables:
  - Antonio Ospite, Jim Paris and Jean-Francois Moine (main authors)
  - Mark Ferrell, who wrote the original prototype; Jim Paris reverse-engineered the USB protocol
  - Richard Kaswy, Max Thrun and Joseph Howse (PS3 Eye improvements)
- **Eugene Zatepyakin**, for [PS3EYEDriver](https://github.com/inspirit/PS3EYEDriver), the libusb port this code follows.
- **[OBS Studio](https://github.com/obsproject/obs-studio)**, whose virtual camera extension makes system-wide use possible without a paid developer account.

## License

This project is licensed under the **GNU General Public License v3.0 or later**. See [LICENSE](LICENSE).

- The camera code is derived from the Linux `ov534` driver (GPL-2.0-or-later) and PS3EYEDriver, which allows distribution under GPLv3.
- The original repository was released under the Apache License 2.0. That license text is kept in [LICENSES/Apache-2.0.txt](LICENSES/Apache-2.0.txt) for the material that came from it.
- OBS Studio is a separate program under its own license. This project only uses OBS's installed virtual camera at runtime and contains no OBS code.
