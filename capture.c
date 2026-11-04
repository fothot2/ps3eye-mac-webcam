// SPDX-License-Identifier: GPL-3.0-or-later
//
// PS3 Eye (OV534 bridge + OV772x sensor) userspace capture via libusb, with an optional
// feed into "OBS Virtual Camera" so the camera works in any macOS app.
//
// The camera protocol, register tables and packet parser are derived from:
//   - Linux gspca ov534 driver (drivers/media/usb/gspca/ov534.c), GPL-2.0-or-later
//     Copyright (C) 2008 Antonio Ospite, (C) 2008 Jim Paris, (C) 2009 Jean-Francois Moine;
//     based on a prototype by Mark Ferrell, USB protocol reverse engineered by Jim Paris;
//     PS3 Eye work by Richard Kaswy, Max Thrun and Joseph Howse.
//   - PS3EYEDriver by Eugene Zatepyakin (https://github.com/inspirit/PS3EYEDriver), a libusb port of the above.
// Started from capture.c in https://github.com/madalintat/PS3Eye-Driver-MacOS-Silicon by Madalin Tatarciuc.
//
// Build: make   (see Makefile)
// Run:   ./capture [--qvga] [--fps N] [seconds] [out.ppm]   save a frame
//        ./capture [--qvga] [--fps N] --vcam               feed "OBS Virtual Camera" until Ctrl-C
//        ./capture --selftest                              check the packet parser without the camera
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <getopt.h>
#include <libusb.h>
#include <CoreMediaIO/CMIOHardware.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <Accelerate/Accelerate.h>

#define PS3EYE_VID 0x1415
#define PS3EYE_PID 0x2000
#define VIDEO_ENDPOINT 0x81
#define TRANSFER_SIZE 65536
#define NUM_TRANSFERS 5
#define PAYLOAD_SIZE 2048  // set by 0x1d writes in bridge tables below

#define MAX_FRAME_SIZE (640 * 480)
static int width = 640, height = 480, frame_size = 640 * 480; // 320x240 with --qvga

#define OV534_REG_ADDRESS   0xf1
#define OV534_REG_SUBADDR   0xf2
#define OV534_REG_WRITE     0xf3
#define OV534_REG_READ      0xf4
#define OV534_REG_OPERATION 0xf5
#define OV534_REG_STATUS    0xf6
#define OV534_OP_WRITE_3    0x37
#define OV534_OP_WRITE_2    0x33
#define OV534_OP_READ_2     0xf9

#define ARRAY_SIZE(a) (int)(sizeof(a) / sizeof((a)[0]))

static const uint8_t ov534_reg_initdata[][2] = {
    { 0xe7, 0x3a },
    { OV534_REG_ADDRESS, 0x42 }, // select OV772x sensor
    { 0x92, 0x01 }, { 0x93, 0x18 }, { 0x94, 0x10 }, { 0x95, 0x10 },
    { 0xE2, 0x00 }, { 0xE7, 0x3E },
    { 0x96, 0x00 }, { 0x97, 0x20 }, { 0x97, 0x20 }, { 0x97, 0x20 }, { 0x97, 0x0A },
    { 0x97, 0x3F }, { 0x97, 0x4A }, { 0x97, 0x20 }, { 0x97, 0x15 }, { 0x97, 0x0B },
    { 0x8E, 0x40 }, { 0x1F, 0x81 }, { 0xC0, 0x50 }, { 0xC1, 0x3C }, { 0xC2, 0x01 },
    { 0xC3, 0x01 }, { 0x50, 0x89 }, { 0x88, 0x08 }, { 0x8D, 0x00 }, { 0x8E, 0x00 },
    { 0x1C, 0x00 }, // video data start (V_FMT)
    { 0x1D, 0x00 }, // RAW8 mode
    { 0x1D, 0x02 }, // payload size 0x0200 * 4 = 2048 bytes
    { 0x1D, 0x00 }, // payload size
    { 0x1D, 0x01 }, // frame size = 0x012C00 * 4 = 307200 bytes (640 * 480 @ 8bpp)
    { 0x1D, 0x2C }, // frame size
    { 0x1D, 0x00 }, // frame size
    { 0x1C, 0x0A }, // video data start (V_CNTL0)
    { 0x1D, 0x08 }, // turn on UVC header
    { 0x1D, 0x0E },
    { 0x34, 0x05 }, { 0xE3, 0x04 }, { 0x89, 0x00 }, { 0x76, 0x00 }, { 0xE7, 0x2E },
    { 0x31, 0xF9 }, { 0x25, 0x42 }, { 0x21, 0xF0 }, { 0xE5, 0x04 }
};

static const uint8_t ov772x_reg_initdata[][2] = {
    { 0x12, 0x80 }, // reset
    { 0x3D, 0x00 },
    { 0x12, 0x01 }, // Processed Bayer RAW (8bit)
    { 0x11, 0x01 }, { 0x14, 0x40 }, { 0x15, 0x00 },
    { 0x63, 0xAA }, // AWB
    { 0x64, 0x87 }, { 0x66, 0x00 }, { 0x67, 0x02 }, { 0x17, 0x26 }, { 0x18, 0xA0 },
    { 0x19, 0x07 }, { 0x1A, 0xF0 }, { 0x29, 0xA0 }, { 0x2A, 0x00 }, { 0x2C, 0xF0 },
    { 0x20, 0x10 }, { 0x4E, 0x0F }, { 0x3E, 0xF3 }, { 0x0D, 0x41 }, { 0x32, 0x00 },
    { 0x13, 0xF0 }, // COM8
    { 0x22, 0x7F }, { 0x23, 0x03 }, { 0x24, 0x40 }, { 0x25, 0x30 }, { 0x26, 0xA1 },
    { 0x2A, 0x00 }, { 0x2B, 0x00 }, { 0x13, 0xF7 }, { 0x0C, 0xC0 },
    { 0x11, 0x00 }, { 0x0D, 0x41 },
    { 0x8E, 0x00 }  // De-noise threshold
};

static const uint8_t bridge_start_vga[][2] = {
    {0x1c, 0x00}, {0x1d, 0x00}, {0x1d, 0x02}, {0x1d, 0x00},
    {0x1d, 0x01}, {0x1d, 0x2C}, {0x1d, 0x00}, // frame size 307200
    {0xc0, 0x50}, {0xc1, 0x3c},
};

static const uint8_t sensor_start_vga[][2] = {
    {0x12, 0x01}, {0x17, 0x26}, {0x18, 0xa0}, {0x19, 0x07},
    {0x1a, 0xf0}, {0x29, 0xa0}, {0x2c, 0xf0}, {0x65, 0x20},
};

static const uint8_t bridge_start_qvga[][2] = {
    {0x1c, 0x00}, {0x1d, 0x00}, {0x1d, 0x02}, {0x1d, 0x00},
    {0x1d, 0x00}, {0x1d, 0x4b}, {0x1d, 0x00}, // frame size 76800
    {0xc0, 0x28}, {0xc1, 0x1e},
};

static const uint8_t sensor_start_qvga[][2] = {
    {0x12, 0x41}, {0x17, 0x3f}, {0x18, 0x50}, {0x19, 0x03},
    {0x1a, 0x78}, {0x29, 0x50}, {0x2c, 0x78}, {0x65, 0x2f},
};

// Frame rates, highest first: fps, sensor CLKRC (0x11), sensor COM4 (0x0d), bridge clock (0xe5).
// The reference's higher rates (83 VGA, 205/290 QVGA) give partly corrupt video and are left out.
struct rate { uint16_t fps; uint8_t r11, r0d, re5; };
static const struct rate rate_vga[] = {
    {75, 0x01, 0x81, 0x02}, {60, 0x00, 0x41, 0x04}, {50, 0x01, 0x41, 0x02}, {40, 0x02, 0xc1, 0x04},
    {30, 0x04, 0x81, 0x02}, {25, 0x00, 0x01, 0x02}, {20, 0x04, 0x41, 0x02}, {15, 0x09, 0x81, 0x02},
    {10, 0x09, 0x41, 0x02}, {8, 0x02, 0x01, 0x02}, {5, 0x04, 0x01, 0x02}, {3, 0x06, 0x01, 0x02},
    {2, 0x09, 0x01, 0x02},
};
static const struct rate rate_qvga[] = {
    {187, 0x01, 0x81, 0x02}, {150, 0x00, 0x41, 0x04}, {137, 0x02, 0xc1, 0x02}, {125, 0x01, 0x41, 0x02},
    {100, 0x02, 0xc1, 0x04}, {90, 0x03, 0x81, 0x02}, {75, 0x04, 0x81, 0x02}, {60, 0x04, 0xc1, 0x04},
    {50, 0x04, 0x41, 0x02}, {40, 0x06, 0x81, 0x03}, {37, 0x00, 0x01, 0x04}, {30, 0x04, 0x41, 0x04},
    {17, 0x18, 0xc1, 0x02}, {15, 0x18, 0x81, 0x02}, {12, 0x02, 0x01, 0x04}, {10, 0x18, 0x41, 0x02},
    {7, 0x04, 0x01, 0x04}, {5, 0x06, 0x01, 0x04}, {3, 0x09, 0x01, 0x04}, {2, 0x18, 0x01, 0x02},
};

// UVC payload header flags
#define UVC_STREAM_ERR (1 << 6)
#define UVC_STREAM_PTS (1 << 2)
#define UVC_STREAM_EOF (1 << 1)
#define UVC_STREAM_FID (1 << 0)

enum packet_type { DISCARD_PACKET, FIRST_PACKET, INTER_PACKET, LAST_PACKET };

static libusb_device_handle *dev;
static volatile sig_atomic_t stop_requested;
static int active_transfers;

static uint8_t cur_frame[MAX_FRAME_SIZE];   // frame being assembled
static uint8_t last_frame[MAX_FRAME_SIZE];  // last complete frame
static uint32_t cur_len;
static enum packet_type last_packet_type = DISCARD_PACKET;
static uint32_t last_pts;
static uint16_t last_fid;
static int frames_done, frames_dropped;
static void vcam_send(const uint8_t *bayer);
static CMSimpleQueueRef vcam_queue;

// --- bridge / sensor register access ---

static void ov534_reg_write(uint16_t reg, uint8_t val) {
    // Value goes in the 1-byte data stage, not wValue.
    int ret = libusb_control_transfer(dev,
        LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
        0x01, 0x00, reg, &val, 1, 500);
    if (ret < 0) fprintf(stderr, "write 0x%02x failed: %s\n", reg, libusb_error_name(ret));
}

static uint8_t ov534_reg_read(uint16_t reg) {
    uint8_t val = 0;
    int ret = libusb_control_transfer(dev,
        LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE,
        0x01, 0x00, reg, &val, 1, 500);
    if (ret < 0) fprintf(stderr, "read 0x%02x failed: %s\n", reg, libusb_error_name(ret));
    return val;
}

static int sccb_check_status(void) {
    for (int i = 0; i < 5; i++) {
        uint8_t data = ov534_reg_read(OV534_REG_STATUS);
        switch (data) {
        case 0x00: return 1;
        case 0x04: return 0;
        case 0x03: break;
        default: fprintf(stderr, "sccb status 0x%02x, attempt %d/5\n", data, i + 1);
        }
    }
    return 0;
}

static void sccb_reg_write(uint8_t reg, uint8_t val) {
    ov534_reg_write(OV534_REG_SUBADDR, reg);
    ov534_reg_write(OV534_REG_WRITE, val);
    ov534_reg_write(OV534_REG_OPERATION, OV534_OP_WRITE_3);
    if (!sccb_check_status()) fprintf(stderr, "sccb_reg_write 0x%02x failed\n", reg);
}

static uint8_t sccb_reg_read(uint16_t reg) {
    ov534_reg_write(OV534_REG_SUBADDR, (uint8_t)reg);
    ov534_reg_write(OV534_REG_OPERATION, OV534_OP_WRITE_2);
    if (!sccb_check_status()) fprintf(stderr, "sccb_reg_read failed 1\n");
    ov534_reg_write(OV534_REG_OPERATION, OV534_OP_READ_2);
    if (!sccb_check_status()) fprintf(stderr, "sccb_reg_read failed 2\n");
    return ov534_reg_read(OV534_REG_READ);
}

static void reg_w_array(const uint8_t (*data)[2], int len) {
    for (; len > 0; len--, data++) ov534_reg_write((*data)[0], (*data)[1]);
}

static void sccb_w_array(const uint8_t (*data)[2], int len) {
    for (; len > 0; len--, data++) sccb_reg_write((*data)[0], (*data)[1]);
}

static void ov534_set_led(int on) {
    ov534_reg_write(0x21, ov534_reg_read(0x21) | 0x80);
    uint8_t data = ov534_reg_read(0x23);
    ov534_reg_write(0x23, on ? (data | 0x80) : (data & ~0x80));
    if (!on) ov534_reg_write(0x21, ov534_reg_read(0x21) & ~0x80);
}

static void camera_init(void) {
    ov534_reg_write(0xe7, 0x3a); // reset bridge
    ov534_reg_write(0xe0, 0x08);
    usleep(100000);
    ov534_reg_write(OV534_REG_ADDRESS, 0x42);
    sccb_reg_write(0x12, 0x80); // reset sensor
    usleep(10000);

    sccb_reg_read(0x0a); // first read after reset is junk, as in the reference
    uint16_t id = sccb_reg_read(0x0a) << 8;
    sccb_reg_read(0x0b);
    id |= sccb_reg_read(0x0b);
    printf("Sensor ID: %04x\n", id); // OV7720/OV7725 report 7721

    reg_w_array(ov534_reg_initdata, ARRAY_SIZE(ov534_reg_initdata));
    sccb_w_array(ov772x_reg_initdata, ARRAY_SIZE(ov772x_reg_initdata));
    ov534_reg_write(0xe0, 0x09);
}

// Returns the frame rate actually set: the highest supported rate not above fps (or the lowest one).
static int camera_start(int fps) {
    const struct rate *r = rate_vga;
    int n = ARRAY_SIZE(rate_vga);
    if (width == 320) {
        reg_w_array(bridge_start_qvga, ARRAY_SIZE(bridge_start_qvga));
        sccb_w_array(sensor_start_qvga, ARRAY_SIZE(sensor_start_qvga));
        r = rate_qvga;
        n = ARRAY_SIZE(rate_qvga);
    } else {
        reg_w_array(bridge_start_vga, ARRAY_SIZE(bridge_start_vga));
        sccb_w_array(sensor_start_vga, ARRAY_SIZE(sensor_start_vga));
    }
    while (n > 1 && fps < r->fps) { r++; n--; }
    sccb_reg_write(0x11, r->r11);
    sccb_reg_write(0x0d, r->r0d);
    ov534_reg_write(0xe5, r->re5);

    // Auto gain/exposure/white balance on, so a webcam image looks sane without tuning.
    sccb_reg_write(0x13, 0xf7);
    sccb_reg_write(0x64, sccb_reg_read(0x64) | 0x03);
    sccb_reg_write(0x63, 0xe0);
    // Reference defaults: sharpness 0, contrast 37, brightness 20, hue 143, RGB balance 128.
    sccb_reg_write(0x91, 0); sccb_reg_write(0x8E, 0);
    sccb_reg_write(0x9C, 37);
    sccb_reg_write(0x9B, 20);
    sccb_reg_write(0x01, 143);
    sccb_reg_write(0x43, 128); sccb_reg_write(0x42, 128); sccb_reg_write(0x44, 128);
    // No flip: bits set mean "not flipped" on this sensor.
    sccb_reg_write(0x0c, sccb_reg_read(0x0c) | 0xc0);

    ov534_set_led(1);
    ov534_reg_write(0xe0, 0x00); // start stream
    return r->fps;
}

static void camera_stop(void) {
    ov534_reg_write(0xe0, 0x09);
    ov534_set_led(0);
}

// --- packet parsing ---

static void frame_add(enum packet_type type, const uint8_t *data, int len) {
    if (type == FIRST_PACKET) {
        cur_len = 0;
    } else if (last_packet_type == DISCARD_PACKET) {
        if (type == LAST_PACKET) { last_packet_type = type; cur_len = 0; }
        return;
    } else if (last_packet_type == LAST_PACKET) {
        return;
    }

    if (len > 0) {
        if (cur_len + len > (uint32_t)frame_size) {
            type = DISCARD_PACKET;
            cur_len = 0;
        } else {
            memcpy(cur_frame + cur_len, data, len);
            cur_len += len;
        }
    }
    last_packet_type = type;

    if (type == LAST_PACKET) {
        memcpy(last_frame, cur_frame, frame_size);
        frames_done++;
        if (vcam_queue) vcam_send(last_frame);
        cur_len = 0;
    }
}

// Each bulk transfer is a run of fixed-size payloads, each starting with a 12-byte UVC header.
static void pkt_scan(const uint8_t *data, int remaining) {
    while (remaining > 0) {
        int len = remaining < PAYLOAD_SIZE ? remaining : PAYLOAD_SIZE;
        const uint8_t *p = data;
        data += len;
        remaining -= len;

        if (len < 12 || p[0] != 12 || (p[1] & UVC_STREAM_ERR) || !(p[1] & UVC_STREAM_PTS)) {
            if (last_packet_type == INTER_PACKET) frames_dropped++;
            frame_add(DISCARD_PACKET, NULL, 0);
            continue;
        }

        uint32_t pts = (uint32_t)p[5] << 24 | p[4] << 16 | p[3] << 8 | p[2];
        uint16_t fid = p[1] & UVC_STREAM_FID;

        if (pts != last_pts || fid != last_fid) {
            if (last_packet_type == INTER_PACKET) { // previous frame incomplete
                frames_dropped++;
                frame_add(DISCARD_PACKET, NULL, 0);
            }
            last_pts = pts;
            last_fid = fid;
            frame_add(FIRST_PACKET, p + 12, len - 12);
        } else if (p[1] & UVC_STREAM_EOF) {
            last_pts = 0;
            if (cur_len + len - 12 != (uint32_t)frame_size) {
                frames_dropped++;
                frame_add(DISCARD_PACKET, NULL, 0);
            } else {
                frame_add(LAST_PACKET, p + 12, len - 12);
            }
        } else {
            frame_add(INTER_PACKET, p + 12, len - 12);
        }
    }
}

// --- output ---

// Bilinear debayer of the GRBG pattern (G R / B G) into 4-byte pixels; out[r_off], out[1], out[b_off] get R, G, B
// and out[3] = 255. Edges reflect by 2 so neighbours keep the right colour.
static void debayer(const uint8_t *in, uint8_t *out, int stride, int r_off, int b_off) {
    #define P(x, y) in[((y) < 0 ? (y) + 2 : (y) >= height ? (y) - 2 : (y)) * width + \
                       ((x) < 0 ? (x) + 2 : (x) >= width ? (x) - 2 : (x))]
    for (int y = 0; y < height; y++) {
        uint8_t *o = out + y * stride;
        for (int x = 0; x < width; x++, o += 4) {
            int c = P(x, y);
            int cross = (P(x - 1, y) + P(x + 1, y) + P(x, y - 1) + P(x, y + 1) + 2) >> 2;
            int diag = (P(x - 1, y - 1) + P(x + 1, y - 1) + P(x - 1, y + 1) + P(x + 1, y + 1) + 2) >> 2;
            int horiz = (P(x - 1, y) + P(x + 1, y) + 1) >> 1;
            int vert = (P(x, y - 1) + P(x, y + 1) + 1) >> 1;
            int r, g, b;
            if (!(y & 1)) {
                if (!(x & 1)) { g = c; r = horiz; b = vert; }   // G on R row
                else          { r = c; g = cross; b = diag; }   // R
            } else {
                if (!(x & 1)) { b = c; g = cross; r = diag; }   // B
                else          { g = c; b = horiz; r = vert; }   // G on B row
            }
            o[r_off] = r; o[1] = g; o[b_off] = b; o[3] = 255;
        }
    }
    #undef P
}

static int write_ppm(const char *path, const uint8_t *bayer) {
    static uint8_t rgba[MAX_FRAME_SIZE * 4];
    debayer(bayer, rgba, width * 4, 0, 2);
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); return -1; }
    fprintf(f, "P6\n%d %d\n255\n", width, height);
    for (int i = 0; i < frame_size; i++) fwrite(rgba + i * 4, 1, 3, f);
    return fclose(f);
}

// --- virtual camera: push frames into OBS Virtual Camera's sink stream (OBS's signed Camera Extension) ---

static CMIOObjectID find_obs_device(void) {
    CMIOObjectPropertyAddress addr = { kCMIOHardwarePropertyDevices, kCMIOObjectPropertyScopeGlobal, kCMIOObjectPropertyElementMain };
    UInt32 size = 0, used = 0;
    CMIOObjectGetPropertyDataSize(kCMIOObjectSystemObject, &addr, 0, NULL, &size);
    CMIOObjectID devices[64];
    if (size > sizeof(devices)) size = sizeof(devices);
    CMIOObjectGetPropertyData(kCMIOObjectSystemObject, &addr, 0, NULL, size, &used, devices);
    for (UInt32 i = 0; i < used / sizeof(CMIOObjectID); i++) {
        CFStringRef name = NULL;
        addr.mSelector = kCMIOObjectPropertyName;
        UInt32 n = 0;
        if (CMIOObjectGetPropertyData(devices[i], &addr, 0, NULL, sizeof(name), &n, &name) != 0 || !name) continue;
        int match = CFStringCompare(name, CFSTR("OBS Virtual Camera"), 0) == kCFCompareEqualTo;
        CFRelease(name);
        if (match) return devices[i];
    }
    return 0;
}

static CMIOObjectID vcam_device;
static CMIOStreamID vcam_sink;

static int vcam_sent, vcam_full;

static void queue_altered(CMIOStreamID stream, void *token, void *refcon) { (void)stream; (void)token; (void)refcon; }

static int vcam_open(void) {
    CMIOObjectID device = find_obs_device();
    if (!device) {
        fprintf(stderr, "OBS Virtual Camera not found. Install OBS and click \"Start Virtual Camera\" once.\n");
        return -1;
    }
    CMIOObjectPropertyAddress addr = { kCMIODevicePropertyStreams, kCMIOObjectPropertyScopeGlobal, kCMIOObjectPropertyElementMain };
    CMIOStreamID streams[4];
    UInt32 used = 0;
    CMIOObjectGetPropertyData(device, &addr, 0, NULL, sizeof(streams), &used, streams);
    if (used < 2 * sizeof(CMIOStreamID)) { fprintf(stderr, "OBS Virtual Camera has no sink stream\n"); return -1; }
    // Pick the sink by direction (0 = output, i.e. frames flow into the device) rather than trusting stream order.
    CMIOStreamID sink = 0;
    for (UInt32 i = 0; i < used / sizeof(CMIOStreamID); i++) {
        CMIOObjectPropertyAddress dir_addr = { kCMIOStreamPropertyDirection, kCMIOObjectPropertyScopeGlobal, kCMIOObjectPropertyElementMain };
        UInt32 dir = 1, n = 0;
        CMIOObjectGetPropertyData(streams[i], &dir_addr, 0, NULL, sizeof(dir), &n, &dir);
        if (dir == 0) sink = streams[i];
    }
    if (!sink) { fprintf(stderr, "OBS Virtual Camera has no sink stream\n"); return -1; }
    // Needs a real callback: with NULL the call "succeeds" but hands back no queue.
    OSStatus err = CMIOStreamCopyBufferQueue(sink, queue_altered, NULL, &vcam_queue);
    if (!err && !vcam_queue) err = -1;
    if (!err) err = CMIODeviceStartStream(device, sink);
    if (err) { fprintf(stderr, "starting OBS Virtual Camera sink failed: %d\n", (int)err); return -1; }
    vcam_device = device;
    vcam_sink = sink;
    printf("Streaming into \"OBS Virtual Camera\". Select it in any app. Ctrl-C to stop.\n");
    return 0;
}

// OBS Virtual Camera advertises only 1920x1080 BGRA (at 60 fps); apps show black for other sizes, so scale our
// 4:3 frames (both modes) into it pillarboxed.
#define VCAM_W 1920
#define VCAM_H 1080
#define VCAM_IMG_W (VCAM_H * 4 / 3)

static void vcam_send(const uint8_t *bayer) {
    static CFDictionaryRef attrs;
    if (!attrs) {
        // IOSurface backing lets the buffer cross into the extension process without a copy.
        const void *keys[] = { kCVPixelBufferIOSurfacePropertiesKey };
        const void *vals[] = { CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks) };
        attrs = CFDictionaryCreate(NULL, keys, vals, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFRelease(vals[0]);
    }
    // OBS's extension pulls at most 180 frames/s (3x its advertised 60); skip the debayer/scale work for frames it would drop.
    if (CMSimpleQueueGetCount(vcam_queue) >= CMSimpleQueueGetCapacity(vcam_queue)) { vcam_full++; return; }
    static uint8_t bgra[MAX_FRAME_SIZE * 4];
    debayer(bayer, bgra, width * 4, 2, 0);

    // shortcut: new IOSurface per frame; switch to a CVPixelBufferPool if CPU use matters.
    CVPixelBufferRef pb = NULL;
    CVReturn cv = CVPixelBufferCreate(NULL, VCAM_W, VCAM_H, kCVPixelFormatType_32BGRA, attrs, &pb);
    if (cv != kCVReturnSuccess) { fprintf(stderr, "CVPixelBufferCreate failed: %d\n", cv); return; }
    CVPixelBufferLockBaseAddress(pb, 0);
    uint8_t *base = CVPixelBufferGetBaseAddress(pb);
    size_t row = CVPixelBufferGetBytesPerRow(pb);
    memset(base, 0, row * VCAM_H);
    vImage_Buffer src = { bgra, height, width, width * 4 };
    vImage_Buffer dst = { base + (VCAM_W - VCAM_IMG_W) / 2 * 4, VCAM_H, VCAM_IMG_W, row };
    vImageScale_ARGB8888(&src, &dst, NULL, kvImageNoFlags);
    CVPixelBufferUnlockBaseAddress(pb, 0);

    CMVideoFormatDescriptionRef fmt = NULL;
    CMSampleBufferRef sb = NULL;
    CMSampleTimingInfo timing = { kCMTimeInvalid, CMClockGetTime(CMClockGetHostTimeClock()), kCMTimeInvalid };
    OSStatus err = CMVideoFormatDescriptionCreateForImageBuffer(NULL, pb, &fmt);
    if (!err) err = CMSampleBufferCreateForImageBuffer(NULL, pb, true, NULL, NULL, fmt, &timing, &sb);
    if (err) {
        fprintf(stderr, "building sample buffer failed: %d\n", (int)err);
    } else if (CMSimpleQueueEnqueue(vcam_queue, sb) != 0) {
        CFRelease(sb); // queue full: consumer is behind, drop this frame
        vcam_full++;
    } else {
        vcam_sent++;
    }
    if (fmt) CFRelease(fmt);
    CFRelease(pb);
}

// --- streaming ---

static void LIBUSB_CALL transfer_cb(struct libusb_transfer *t) {
    if (t->status == LIBUSB_TRANSFER_COMPLETED) {
        pkt_scan(t->buffer, t->actual_length);
        if (!stop_requested && libusb_submit_transfer(t) == 0) return;
    } else if (t->status != LIBUSB_TRANSFER_CANCELLED) {
        fprintf(stderr, "transfer failed: %s\n", libusb_error_name(t->status));
        stop_requested = 1;
    }
    active_transfers--;
}

static void on_sigint(int sig) { (void)sig; stop_requested = 1; }

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int selftest_size(int w, int h) {
    width = w; height = h; frame_size = w * h;
    frames_done = frames_dropped = 0;
    last_packet_type = DISCARD_PACKET; last_pts = 0; last_fid = 0;
    memset(last_frame, 0, sizeof(last_frame));

    // Feed 2 synthetic frames split into 2048-byte payloads; payload bytes include 0x0C to catch header-scanning bugs.
    // A frame's short last payload ends the USB transfer, so each frame is scanned as its own transfer.
    int per = PAYLOAD_SIZE - 12, n = (frame_size + per - 1) / per;
    uint8_t *buf = calloc(n, PAYLOAD_SIZE);
    for (int f = 0; f < 2; f++) {
        int off = 0;
        for (int i = 0, left = frame_size; i < n; i++, left -= per) {
            uint8_t *p = buf + off;
            int body = left < per ? left : per;
            p[0] = 12;
            p[1] = UVC_STREAM_PTS | (f & 1) | (i == n - 1 ? UVC_STREAM_EOF : 0);
            p[2] = (uint8_t)(f + 1);
            memset(p + 12, 0x0C, body);
            off += 12 + body;
        }
        pkt_scan(buf, off);
    }
    free(buf);
    int ok = frames_done == 2 && frames_dropped == 0 && last_frame[frame_size - 1] == 0x0C;
    printf("selftest %dx%d: %s (frames=%d dropped=%d)\n", w, h, ok ? "PASS" : "FAIL", frames_done, frames_dropped);
    return ok ? 0 : 1;
}

static int selftest(void) {
    return selftest_size(640, 480) | selftest_size(320, 240);
}

int main(int argc, char **argv) {
    int vcam = 0, fps = 30;
    static const struct option opts[] = {
        { "vcam", no_argument, NULL, 'v' }, { "selftest", no_argument, NULL, 't' },
        { "qvga", no_argument, NULL, 'q' }, { "fps", required_argument, NULL, 'f' }, { 0 }
    };
    for (int c; (c = getopt_long(argc, argv, "", opts, NULL)) != -1;) {
        switch (c) {
        case 'v': vcam = 1; break;
        case 't': return selftest();
        case 'q': width = 320; height = 240; frame_size = width * height; break;
        case 'f': fps = atoi(optarg); break;
        default:
            fprintf(stderr, "usage: %s [--qvga] [--fps N] [--vcam | seconds [out.ppm]] | --selftest\n", argv[0]);
            return 2;
        }
    }
    if (fps <= 0) { fprintf(stderr, "--fps must be a positive number\n"); return 2; }
    int seconds = optind < argc ? atoi(argv[optind]) : 5;
    const char *out = optind + 1 < argc ? argv[optind + 1] : "frame.ppm";

    libusb_context *ctx = NULL;
    int ret = libusb_init(&ctx);
    if (ret < 0) { fprintf(stderr, "libusb_init: %s\n", libusb_error_name(ret)); return 1; }

    dev = libusb_open_device_with_vid_pid(ctx, PS3EYE_VID, PS3EYE_PID);
    if (!dev) { fprintf(stderr, "PS3 Eye not found\n"); libusb_exit(ctx); return 1; }

    // Video is on vendor interface 0 only; the audio interfaces belong to macOS.
    ret = libusb_claim_interface(dev, 0);
    if (ret < 0) {
        fprintf(stderr, "claim interface 0: %s\n", libusb_error_name(ret));
        libusb_close(dev); libusb_exit(ctx); return 1;
    }

    camera_init();
    int actual_fps = camera_start(fps);
    printf("Streaming %dx%d at %d fps\n", width, height, actual_fps);
    libusb_clear_halt(dev, VIDEO_ENDPOINT);
    // Attach only once the camera is ours: starting the sink hides OBS's placeholder even if no frames follow.
    if (vcam && vcam_open() != 0) stop_requested = 1;

    static uint8_t bufs[NUM_TRANSFERS][TRANSFER_SIZE];
    struct libusb_transfer *xfr[NUM_TRANSFERS] = {0};
    for (int i = 0; i < NUM_TRANSFERS; i++) {
        xfr[i] = libusb_alloc_transfer(0);
        libusb_fill_bulk_transfer(xfr[i], dev, VIDEO_ENDPOINT, bufs[i], TRANSFER_SIZE, transfer_cb, NULL, 0);
        ret = libusb_submit_transfer(xfr[i]);
        if (ret < 0) { fprintf(stderr, "submit: %s\n", libusb_error_name(ret)); stop_requested = 1; break; }
        active_transfers++;
    }

    signal(SIGINT, on_sigint);
    double start = now(), end = start + seconds;
    struct timeval tv = { 0, 100000 };
    double next_status = start + 2;
    while (!stop_requested && (vcam || now() < end)) {
        libusb_handle_events_timeout(ctx, &tv);
        if (vcam && now() >= next_status) {
            next_status += 2;
            printf("\rframes %d  sent %d  queue-full %d  queued %d   ", frames_done, vcam_sent, vcam_full, (int)CMSimpleQueueGetCount(vcam_queue));
            fflush(stdout);
        }
    }
    double elapsed = now() - start;

    stop_requested = 1;
    for (int i = 0; i < NUM_TRANSFERS; i++) if (xfr[i]) libusb_cancel_transfer(xfr[i]);
    while (active_transfers > 0) libusb_handle_events_timeout(ctx, &tv);
    for (int i = 0; i < NUM_TRANSFERS; i++) libusb_free_transfer(xfr[i]);

    if (vcam_device) CMIODeviceStopStream(vcam_device, vcam_sink); // brings back OBS's placeholder
    camera_stop();
    libusb_release_interface(dev, 0);
    libusb_close(dev);
    libusb_exit(ctx);

    printf("%d frames in %.1fs (%.1f fps), %d dropped\n", frames_done, elapsed, frames_done / elapsed, frames_dropped);
    if (frames_done == 0) return 1;
    if (vcam) return 0;
    if (write_ppm(out, last_frame) != 0) return 1;
    printf("Saved last frame to %s\n", out);
    return 0;
}
