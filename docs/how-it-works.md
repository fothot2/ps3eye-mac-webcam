# How it works

This page is for people who want to change the code or port it. For setup, see the [README](../README.md).

```
PS3 Eye ──USB bulk──▶ capture (libusb, userspace) ──CoreMediaIO sink──▶ OBS Virtual Camera extension ──▶ FaceTime, Zoom, …
```

## 1. Talking to the camera

The PS3 Eye (USB `1415:2000`) is an **OV534** USB bridge in front of an **OV7720/OV772x** image sensor. It isn't a standard UVC webcam, which is why macOS doesn't recognise it.

| Interface | Class | Who uses it |
|---|---|---|
| 0 | Vendor-specific (video) | `capture` claims this one |
| 2, 3 | USB Audio (4-mic array) | macOS. Leave them alone: the mic array works natively. |

Interface 0 has no macOS driver attached, so `capture` doesn't need root, a kernel extension or any SIP changes.

**Bridge registers.** Vendor control request `0x01`, with `wValue = 0` and `wIndex = register`.
- Write: a 1-byte OUT data stage holding the value. If you put the value in `wValue` instead, the bridge silently ignores it.
- Read: a 1-byte IN data stage.

**Sensor registers** are reached over SCCB (an I²C variant) through bridge registers `0xf1`–`0xf6`. Write the sub-address to `0xf2`, the value to `0xf3` and the operation to `0xf5`, then poll the status in `0xf6`. See `sccb_reg_write` and `sccb_reg_read`.

**Start-up sequence.** This mirrors the Linux driver:
1. Reset the bridge (`0xe7=0x3a`, `0xe0=0x08`).
2. Reset the sensor and read its ID. It should be `7721`.
3. Write `ov534_reg_initdata` and `ov772x_reg_initdata`.
4. Write the VGA or QVGA bridge and sensor tables. QVGA sets sensor `0x12=0x41` and a 76800-byte frame size.
5. Set the frame rate from `rate_vga` or `rate_qvga`: sensor clock divider `0x11`, sensor `0x0d`, bridge clock `0xe5`. For example, VGA at 30 fps is `0x04`, `0x81`, `0x02`. The reference driver's faster rates (83 fps VGA, 205/290 fps QVGA) give partly corrupt video and are left out.
6. Enable auto gain, exposure and white balance.
7. Turn on the LED and start the stream (`0xe0=0x00`).

## 2. Video stream

Frames arrive as **bulk IN on endpoint 0x81**. `capture` keeps 5 × 64 KiB transfers in flight.

- The stream is split into fixed **2048-byte payloads**, each starting with a **12-byte UVC-style header**. The header contains the flags `FID`, `EOF`, `PTS` and `ERR`, and a 32-bit PTS (presentation timestamp).
- A frame starts when the FID or PTS changes. It ends on `EOF`, and only counts if exactly width × height bytes arrived (307200 for VGA, 76800 for QVGA). Otherwise it's dropped.
- A frame's last payload is short. That short USB packet ends the bulk transfer, so the next frame starts at the beginning of a new transfer.
- Don't find headers by searching for the byte `0x0C`: pixel data contains it too. `./capture --selftest` covers exactly this case.

**Pixel format:** 8-bit Bayer, **GRBG** order. `capture` converts it to RGB with a bilinear debayer (`debayer()`).

## 3. Showing up as a camera in every app

On modern macOS, the only supported way to add a system-wide camera is a **CoreMediaIO Camera Extension**. Installing one requires a paid Apple Developer membership. To avoid that, `capture --vcam` feeds **OBS Studio's virtual camera**, which is a Camera Extension that OBS signs and ships.

OBS's extension has two streams: a *source* that apps read and a *sink* that accepts frames. Any process can write to the sink using public CoreMediaIO C APIs:

1. Find the device named `OBS Virtual Camera` (`kCMIOHardwarePropertyDevices` + `kCMIOObjectPropertyName`).
2. Pick the stream whose `kCMIOStreamPropertyDirection` is `0`. That's the sink.
3. Call `CMIOStreamCopyBufferQueue` with a non-NULL callback, then `CMIODeviceStartStream`.
4. For each frame: create an IOSurface-backed 1920×1080 BGRA `CVPixelBuffer`, wrap it in a `CMSampleBuffer`, and `CMSimpleQueueEnqueue` it. If the queue is full, skip the frame before doing the debayer and scaling work.

The extension advertises 60 fps, but its timer pulls from the sink 180 times a second (3 × 60) and forwards every frame. Measured on macOS 27.2: an app received about 175 fps from 320×240 at 187 fps.

Each of these mistakes produced a black feed during development:

| Mistake | Symptom |
|---|---|
| Choosing the sink as "stream index 1", as OBS's own plugin does | On macOS 27 index 1 is the *source*, so we became a viewer and the queue filled up at 10 |
| Passing a NULL callback to `CMIOStreamCopyBufferQueue` | The call returns no error but gives back no queue, so no frames are ever sent |
| Sending 640×480 frames | The extension only advertises 1920×1080 BGRA. Frames are now scaled into 1080p with pillarboxing (vImage). |
| Starting the sink before the PS3 Eye is claimed | A started sink with no frames hides OBS's placeholder and shows black |

When `capture --vcam` exits, it stops the sink and OBS's placeholder image comes back.

## Debugging checklist

- `./capture --vcam` prints `frames / sent / queue-full / queued` every 2 s. `sent` should go up together with `frames`, and `queued` should stay near 0.
  - `queue-full` climbing means the extension isn't consuming frames, so check which stream was chosen.
- `make vcam_probe && ./vcam_probe` reads the virtual camera like an app does. The probe needs camera permission, because macOS gives black frames to readers without it.
- System logs: `/usr/bin/log show --last 2m --predicate 'subsystem BEGINSWITH "com.apple.cmio"'`. In zsh, `log` is a shell builtin, so use the full path.

## References

- Linux driver: [`drivers/media/usb/gspca/ov534.c`](https://github.com/torvalds/linux/blob/master/drivers/media/usb/gspca/ov534.c)
- [inspirit/PS3EYEDriver](https://github.com/inspirit/PS3EYEDriver): libusb port, `src/ps3eye.cpp`
- OBS virtual camera: [`plugins/mac-virtualcam`](https://github.com/obsproject/obs-studio/tree/master/plugins/mac-virtualcam)
