/*
 * Radicode-Exporter
 *
 * MQTT, Home Assistant Discovery, and Prometheus exporter for RadiaCode 10x
 * radiation detectors over USB.
 *
 * Copyright (C) 2026 Richard Cornwell <rcp@techtoknow.net>
 *
 * This program is free software: you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the Free
 * Software Foundation, either version 3 of the License, or (at your option)
 * any later version.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define _GNU_SOURCE

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <getopt.h>
#include <libusb-1.0/libusb.h>
#include <math.h>
#include <microhttpd.h>
#include <mosquitto.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include "spectrum.h"

/* ----------------------------- RadiaCode constants ----------------------------- */

#define RC_USB_VID       0x0483
#define RC_USB_PID       0xF123
#define RC_EP_OUT        0x01
#define RC_EP_IN         0x81
#define RC_USB_IFACE     0
#define RC_MAX_PACKET    256

#define RC_CMD_SET_EXCHANGE       0x0007
#define RC_CMD_GET_STATUS         0x0005
#define RC_CMD_SET_TIME           0x0A04
#define RC_CMD_RD_VIRT_SFR        0x0824
#define RC_CMD_WR_VIRT_SFR        0x0825
#define RC_CMD_RD_VIRT_STRING     0x0826
#define RC_CMD_WR_VIRT_STRING 0x0827
#define RC_CMD_RD_VIRT_SFR_BATCH  0x082A

#define RC_VS_DATA_BUF      0x00000100u
#define RC_VS_CONFIGURATION 0x00000002u
#define RC_VS_SPECTRUM 0x00000200u
#define RC_VS_SPEC_ACCUM 0x00000205u
#define RC_SPECTRUM_INTERVAL_SECONDS 60
#define RC_SPECTRUM_RESET_MAX_DURATION 30
#define RC_VSFR_DEVICE_TIME 0x00000504u
#define RC_VSFR_DOSE_RESET 0x00008007u
#define RC_VSFR_CPS         0x00008020u
#define RC_VSFR_DR_UR_H     0x00008021u
#define RC_VSFR_DS_UR       0x00008022u
#define RC_VSFR_TEMP_DEGC   0x00008024u

/* ----------------------------- Config ----------------------------- */

typedef struct {
    char device_name[128];
    char device_id[128];
    char usb_serial[128];

    int poll_interval_seconds;
    int usb_timeout_ms;
    bool debug;

    char mqtt_host[256];
    int mqtt_port;
    char mqtt_username[256];
    char mqtt_password[256];
    char mqtt_client_id[128];
    char mqtt_base_topic[256];
    bool mqtt_retain;
    int mqtt_qos;

    bool ha_enabled;
    char ha_discovery_prefix[128];
    char ha_device_manufacturer[128];
    char ha_device_model[128];

    bool exporter_enabled;
    bool spectrum_enabled;
    char exporter_listen[64];
    int exporter_port;
} config_t;

static config_t cfg = {
    .device_name = "RadiaCode 103",
    .device_id = "radiacode_103",
    .usb_serial = "",

    .poll_interval_seconds = 10,
    .usb_timeout_ms = 3000,
    .debug = false,

    .mqtt_host = "127.0.0.1",
    .mqtt_port = 1883,
    .mqtt_username = "",
    .mqtt_password = "",
    .mqtt_client_id = "radicode-exporter",
    .mqtt_base_topic = "radiacode/103",
    .mqtt_retain = true,
    .mqtt_qos = 0,

    .ha_enabled = true,
    .ha_discovery_prefix = "homeassistant",
    .ha_device_manufacturer = "RadiaCode",
    .ha_device_model = "RadiaCode 103",

    .exporter_enabled = true,
    .exporter_listen = "0.0.0.0",
    .exporter_port = 9788
};

/* ----------------------------- Runtime state ----------------------------- */

typedef struct {
    pthread_mutex_t lock;

    double cps;
    double dose_rate_usvh;
    double dose_usv;
    double temp_c;
    int connected;
    int mqtt_connected;
    int last_usb_ok;
    int poll_errors;
    int publish_errors;

    time_t last_poll_ts;
    time_t start_ts;
    time_t spectrum_sample_ts;
    struct rc_spectrum spectrum;

    char last_error[256];
} metrics_t;

static metrics_t g = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .start_ts = 0
};

static volatile sig_atomic_t running = 1;
static struct mosquitto *mosq = NULL;
static struct MHD_Daemon *httpd = NULL;

/* ----------------------------- Helpers ----------------------------- */

static void log_msg(const char *level, const char *fmt, ...) {
    va_list ap;
    time_t now = time(NULL);
    struct tm tmv;
    char ts[64];

    localtime_r(&now, &tmv);
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tmv);

    fprintf(stderr, "[%s] [%s] ", ts, level);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static void set_error(const char *fmt, ...) {
    va_list ap;
    pthread_mutex_lock(&g.lock);
    va_start(ap, fmt);
    vsnprintf(g.last_error, sizeof(g.last_error), fmt, ap);
    va_end(ap);
    pthread_mutex_unlock(&g.lock);
}

static char *trim(char *s) {
    char *end;

    while (*s && isspace((unsigned char)*s)) s++;
    if (*s == 0) return s;

    end = s + strlen(s) - 1;
    while (end > s && isspace((unsigned char)*end)) *end-- = 0;
    return s;
}

static bool parse_bool(const char *v) {
    return strcasecmp(v, "1") == 0 ||
           strcasecmp(v, "true") == 0 ||
           strcasecmp(v, "yes") == 0 ||
           strcasecmp(v, "on") == 0;
}

static void safe_copy(char *dst, size_t dst_sz, const char *src) {
    if (!dst || dst_sz == 0) return;
    snprintf(dst, dst_sz, "%s", src ? src : "");
}

static void str_slug(char *s) {
    for (; *s; s++) {
        if (isalnum((unsigned char)*s)) {
            *s = (char)tolower((unsigned char)*s);
        } else {
            *s = '_';
        }
    }
}

static uint32_t rd_le32(const uint8_t *p) {
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void wr_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
}

static void wr_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

static void hex_dump(const char *prefix, const uint8_t *buf, int len) {
    if (!cfg.debug) return;
    fprintf(stderr, "%s (%d):", prefix, len);
    for (int i = 0; i < len; i++) fprintf(stderr, " %02x", buf[i]);
    fprintf(stderr, "\n");
}

static void hex_dump_always(const char *prefix, const uint8_t *buf, int len) {
    fprintf(stderr, "%s (%d):", prefix, len);
    for (int i = 0; i < len; i++) fprintf(stderr, " %02x", buf[i]);
    fprintf(stderr, "\n");
}


/* ----------------------------- INI parser ----------------------------- */

static int load_config(const char *path) {
    FILE *f = fopen(path, "r");
    char line[1024];
    char section[64] = "";

    if (!f) {
        log_msg("WARN", "Could not open %s: %s. Using defaults.", path, strerror(errno));
        return -1;
    }

    while (fgets(line, sizeof(line), f)) {
        char *p = trim(line);
        char *eq, *key, *val;

        if (*p == 0 || *p == '#' || *p == ';') continue;

        if (*p == '[') {
            char *r = strchr(p, ']');
            if (r) {
                *r = 0;
                safe_copy(section, sizeof(section), trim(p + 1));
            }
            continue;
        }

        eq = strchr(p, '=');
        if (!eq) continue;
        *eq = 0;
        key = trim(p);
        val = trim(eq + 1);

        if (strcasecmp(section, "device") == 0) {
            if (strcasecmp(key, "name") == 0) safe_copy(cfg.device_name, sizeof(cfg.device_name), val);
            else if (strcasecmp(key, "id") == 0) safe_copy(cfg.device_id, sizeof(cfg.device_id), val);
            else if (strcasecmp(key, "usb_serial") == 0) safe_copy(cfg.usb_serial, sizeof(cfg.usb_serial), val);
            else if (strcasecmp(key, "poll_interval_seconds") == 0) cfg.poll_interval_seconds = atoi(val);
            else if (strcasecmp(key, "usb_timeout_ms") == 0) cfg.usb_timeout_ms = atoi(val);
            else if (strcasecmp(key, "debug") == 0) cfg.debug = parse_bool(val);
        } else if (strcasecmp(section, "mqtt") == 0) {
            if (strcasecmp(key, "host") == 0) safe_copy(cfg.mqtt_host, sizeof(cfg.mqtt_host), val);
            else if (strcasecmp(key, "port") == 0) cfg.mqtt_port = atoi(val);
            else if (strcasecmp(key, "username") == 0) safe_copy(cfg.mqtt_username, sizeof(cfg.mqtt_username), val);
            else if (strcasecmp(key, "password") == 0) safe_copy(cfg.mqtt_password, sizeof(cfg.mqtt_password), val);
            else if (strcasecmp(key, "client_id") == 0) safe_copy(cfg.mqtt_client_id, sizeof(cfg.mqtt_client_id), val);
            else if (strcasecmp(key, "base_topic") == 0) safe_copy(cfg.mqtt_base_topic, sizeof(cfg.mqtt_base_topic), val);
            else if (strcasecmp(key, "retain") == 0) cfg.mqtt_retain = parse_bool(val);
            else if (strcasecmp(key, "qos") == 0) cfg.mqtt_qos = atoi(val);
        } else if (strcasecmp(section, "homeassistant") == 0) {
            if (strcasecmp(key, "enabled") == 0) cfg.ha_enabled = parse_bool(val);
            else if (strcasecmp(key, "discovery_prefix") == 0) safe_copy(cfg.ha_discovery_prefix, sizeof(cfg.ha_discovery_prefix), val);
            else if (strcasecmp(key, "manufacturer") == 0) safe_copy(cfg.ha_device_manufacturer, sizeof(cfg.ha_device_manufacturer), val);
            else if (strcasecmp(key, "model") == 0) safe_copy(cfg.ha_device_model, sizeof(cfg.ha_device_model), val);
        } else if (strcasecmp(section, "exporter") == 0) {
            if (strcasecmp(key, "enabled") == 0) cfg.exporter_enabled = parse_bool(val);
            else if (strcasecmp(key, "spectrum_enabled") == 0)
                cfg.spectrum_enabled = parse_bool(val);
            else if (strcasecmp(key, "listen") == 0) safe_copy(cfg.exporter_listen, sizeof(cfg.exporter_listen), val);
            else if (strcasecmp(key, "port") == 0) cfg.exporter_port = atoi(val);
        }
    }

    fclose(f);

    if (cfg.poll_interval_seconds < 1) cfg.poll_interval_seconds = 1;
    if (cfg.usb_timeout_ms < 500) cfg.usb_timeout_ms = 500;
    if (cfg.mqtt_port <= 0) cfg.mqtt_port = 1883;
    if (cfg.mqtt_qos < 0 || cfg.mqtt_qos > 2) cfg.mqtt_qos = 0;
    if (cfg.exporter_port <= 0) cfg.exporter_port = 9788;

    if (cfg.device_id[0] == 0) safe_copy(cfg.device_id, sizeof(cfg.device_id), cfg.device_name);
    str_slug(cfg.device_id);

    return 0;
}

/* ----------------------------- USB / RadiaCode ----------------------------- */

typedef struct {
    libusb_context *ctx;
    libusb_device_handle *dev;
    uint8_t seq;
    int ep_out_type;
    int ep_in_type;
} rc_usb_t;


static const char *usb_ep_type_name(int t) {
    switch (t) {
        case LIBUSB_TRANSFER_TYPE_CONTROL: return "control";
        case LIBUSB_TRANSFER_TYPE_ISOCHRONOUS: return "isochronous";
        case LIBUSB_TRANSFER_TYPE_BULK: return "bulk";
        case LIBUSB_TRANSFER_TYPE_INTERRUPT: return "interrupt";
        default: return "unknown";
    }
}

static void rc_detect_endpoint_types(rc_usb_t *rc) {
    struct libusb_config_descriptor *cfgd = NULL;
    int r;

    rc->ep_out_type = LIBUSB_TRANSFER_TYPE_BULK;
    rc->ep_in_type = LIBUSB_TRANSFER_TYPE_BULK;

    r = libusb_get_active_config_descriptor(libusb_get_device(rc->dev), &cfgd);
    if (r != 0 || !cfgd) {
        log_msg("WARN", "Could not read active USB config descriptor: %s; defaulting to bulk", libusb_error_name(r));
        return;
    }

    for (int i = 0; i < cfgd->bNumInterfaces; i++) {
        const struct libusb_interface *iface = &cfgd->interface[i];
        for (int j = 0; j < iface->num_altsetting; j++) {
            const struct libusb_interface_descriptor *alt = &iface->altsetting[j];
            for (int k = 0; k < alt->bNumEndpoints; k++) {
                const struct libusb_endpoint_descriptor *ep = &alt->endpoint[k];
                int type = ep->bmAttributes & LIBUSB_TRANSFER_TYPE_MASK;

                if (ep->bEndpointAddress == RC_EP_OUT) rc->ep_out_type = type;
                if (ep->bEndpointAddress == RC_EP_IN) rc->ep_in_type = type;
            }
        }
    }

    log_msg("INFO", "USB endpoints: OUT 0x%02x=%s, IN 0x%02x=%s",
            RC_EP_OUT, usb_ep_type_name(rc->ep_out_type),
            RC_EP_IN, usb_ep_type_name(rc->ep_in_type));

    libusb_free_config_descriptor(cfgd);
}

static int rc_xfer_out(rc_usb_t *rc, uint8_t *buf, int len, int *transferred, unsigned int timeout_ms) {
    if (rc->ep_out_type == LIBUSB_TRANSFER_TYPE_INTERRUPT) {
        return libusb_interrupt_transfer(rc->dev, RC_EP_OUT, buf, len, transferred, timeout_ms);
    }
    return libusb_bulk_transfer(rc->dev, RC_EP_OUT, buf, len, transferred, timeout_ms);
}

static int rc_xfer_in(rc_usb_t *rc, uint8_t *buf, int len, int *transferred, unsigned int timeout_ms) {
    if (rc->ep_in_type == LIBUSB_TRANSFER_TYPE_INTERRUPT) {
        return libusb_interrupt_transfer(rc->dev, RC_EP_IN, buf, len, transferred, timeout_ms);
    }
    return libusb_bulk_transfer(rc->dev, RC_EP_IN, buf, len, transferred, timeout_ms);
}

static void rc_flush_input(rc_usb_t *rc, unsigned int first_timeout_ms) {
    /*
     * RadiaCode can leave continuation packets queued if a previous run was
     * killed or if we timed out halfway through a large DATA_BUF response.
     * Drain them before starting a new command and after command failures.
     */
    uint8_t tmp[RC_MAX_PACKET];
    int total = 0;

    for (int i = 0; i < 64; i++) {
        int got = 0;
        unsigned int tmo = (i == 0) ? first_timeout_ms : 25;
        int r = rc_xfer_in(rc, tmp, sizeof(tmp), &got, tmo);

        if (r == LIBUSB_ERROR_TIMEOUT || got <= 0) break;

        if (r != 0) {
            if (cfg.debug) {
                log_msg("WARN", "USB input flush stopped: %s", libusb_error_name(r));
            }
            break;
        }

        total += got;

        if (cfg.debug) {
            hex_dump("USB FLUSH RX", tmp, got);
        }

        /*
         * If we got a short packet, odds are high the device has finished
         * sending the stale response. Try one more quick read, then stop on
         * timeout.
         */
        if (got < RC_MAX_PACKET) {
            continue;
        }
    }

    if (total > 0) {
        log_msg("INFO", "Flushed %d stale USB RX bytes", total);
    }
}


static int rc_usb_open(rc_usb_t *rc) {
    memset(rc, 0, sizeof(*rc));

    int r = libusb_init(&rc->ctx);
    if (r != 0) {
        set_error("libusb_init failed: %s", libusb_error_name(r));
        return -1;
    }

    rc->dev = libusb_open_device_with_vid_pid(rc->ctx, RC_USB_VID, RC_USB_PID);
    if (!rc->dev) {
        set_error("RadiaCode USB device not found VID=%04x PID=%04x", RC_USB_VID, RC_USB_PID);
        libusb_exit(rc->ctx);
        rc->ctx = NULL;
        return -1;
    }

    libusb_set_auto_detach_kernel_driver(rc->dev, 1);

    /*
     * PyUSB usually handles this quietly. In plain libusb C, setting
     * configuration explicitly helps on some Linux hosts.
     */
    r = libusb_set_configuration(rc->dev, 1);
    if (r != 0 && r != LIBUSB_ERROR_BUSY) {
        log_msg("WARN", "libusb_set_configuration(1) failed: %s", libusb_error_name(r));
    }

    if (libusb_kernel_driver_active(rc->dev, RC_USB_IFACE) == 1) {
        r = libusb_detach_kernel_driver(rc->dev, RC_USB_IFACE);
        if (r != 0) {
            log_msg("WARN", "Could not detach kernel driver: %s", libusb_error_name(r));
        }
    }

    r = libusb_claim_interface(rc->dev, RC_USB_IFACE);
    if (r != 0) {
        set_error("libusb_claim_interface failed: %s", libusb_error_name(r));
        libusb_close(rc->dev);
        libusb_exit(rc->ctx);
        memset(rc, 0, sizeof(*rc));
        return -1;
    }

    rc_detect_endpoint_types(rc);

    /*
     * Drain old response fragments left behind by a killed previous process or
     * a timeout. This prevents the next command from seeing stale DATA_BUF bytes.
     */
    rc_flush_input(rc, 250);

    log_msg("INFO", "Opened RadiaCode USB device VID=%04x PID=%04x", RC_USB_VID, RC_USB_PID);
    return 0;
}

static void rc_usb_close(rc_usb_t *rc) {
    if (!rc) return;
    if (rc->dev) {
        libusb_release_interface(rc->dev, RC_USB_IFACE);
        libusb_close(rc->dev);
    }
    if (rc->ctx) libusb_exit(rc->ctx);
    memset(rc, 0, sizeof(*rc));
}

/*
 * Execute a RadiaCode command.
 *
 * Frame used by public examples:
 *   byte 0: total request length
 *   byte 1: sequence, usually 0x80..0x9f
 *   byte 2-3: little-endian command
 *   byte 4..: payload
 *
 * Response:
 *   byte 0: response length
 *   byte 1: sequence
 *   byte 2-3: status/command-ish header
 *   byte 4..: payload returned to caller
 */

static int rc_execute(rc_usb_t *rc,
                      uint16_t cmd,
                      const uint8_t *payload,
                      int payload_len,
                      uint8_t *out,
                      int out_sz,
                      int *out_len) {
    uint8_t req[RC_MAX_PACKET];
    uint8_t rx[8192];
    uint8_t chunk[RC_MAX_PACKET];
    uint8_t seq = (uint8_t)(0x80u + (rc->seq & 0x1fu));
    int request_body_len = 4 + payload_len;
    int full_request_len = 4 + request_body_len;
    int transferred = 0;
    int total = 0;
    int r;

    if (payload_len < 0 || full_request_len > (int)sizeof(req)) {
        set_error("request too large");
        return -1;
    }

    memset(req, 0, sizeof(req));
    wr_le32(&req[0], (uint32_t)request_body_len);
    wr_le16(&req[4], cmd);
    req[6] = 0x00;
    req[7] = seq;
    if (payload_len > 0 && payload) memcpy(&req[8], payload, payload_len);

    hex_dump("USB TX", req, full_request_len);

    r = rc_xfer_out(rc, req, full_request_len, &transferred, cfg.usb_timeout_ms);
    if (r != 0 || transferred != full_request_len) {
        set_error("USB write failed: %s transferred=%d/%d", libusb_error_name(r), transferred, full_request_len);
        rc_flush_input(rc, 25);
        return -1;
    }

    /*
     * Read the complete response. DATA_BUF can be much larger than one 256-byte
     * USB packet. Your log showed a response body length of 0x0425 bytes; if we
     * only read the first packet, the remaining packets poison the next command.
     */
    for (int trial = 0; trial < 3; trial++) {
        memset(chunk, 0, sizeof(chunk));
        transferred = 0;
        r = rc_xfer_in(rc, chunk, sizeof(chunk), &transferred, cfg.usb_timeout_ms);
        if (r == 0 && transferred > 0) break;
        if (trial == 2) {
            set_error("USB read failed: %s", libusb_error_name(r));
            rc_flush_input(rc, 25);
            return -1;
        }
    }

    /*
     * First USB packet can never be larger than chunk. Clamp against chunk, not
     * rx, so GCC does not correctly warn that memcpy might read past chunk.
     */
    if (transferred > (int)sizeof(chunk)) transferred = sizeof(chunk);
    memcpy(rx, chunk, (size_t)transferred);
    total = transferred;

    if (total < 8) {
        hex_dump("USB RX", rx, total);
        set_error("short USB response: %d bytes", total);
        return -1;
    }

    uint32_t response_length = rd_le32(&rx[0]);  /* body length, not total length */
    int expected_total = (int)response_length + 4;

    if (expected_total < 8 || expected_total > (int)sizeof(rx)) {
        /* Be tolerant, but do not spin forever on nonsense. */
        expected_total = total;
    }

    while (total < expected_total) {
        int got = 0;
        int want = expected_total - total;
        if (want > RC_MAX_PACKET) want = RC_MAX_PACKET;
        if (want > (int)sizeof(rx) - total) want = (int)sizeof(rx) - total;

        r = rc_xfer_in(rc, &rx[total], want, &got, cfg.usb_timeout_ms);
        if (r != 0 || got <= 0) {
            set_error("USB continuation read failed: %s got=%d total=%d expected=%d",
                      libusb_error_name(r), got, total, expected_total);
            return -1;
        }
        total += got;
    }

    hex_dump("USB RX", rx, total);

    int body_offset = 4;
    int body_len = expected_total - 4;

    if (body_len < 4) {
        set_error("short response body: %d bytes response_length=%u transferred=%d",
                  body_len, response_length, total);
        return -1;
    }

    if (rx[body_offset + 0] != (uint8_t)(cmd & 0xff) ||
        rx[body_offset + 1] != (uint8_t)((cmd >> 8) & 0xff) ||
        rx[body_offset + 2] != 0x00 ||
        rx[body_offset + 3] != seq) {
        set_error("response header mismatch: expected %02x %02x 00 %02x got %02x %02x %02x %02x",
                  (uint8_t)(cmd & 0xff), (uint8_t)((cmd >> 8) & 0xff), seq,
                  rx[body_offset + 0], rx[body_offset + 1], rx[body_offset + 2], rx[body_offset + 3]);
        rc_flush_input(rc, 25);
        return -1;
    }

    int data_len = body_len - 4;
    if (data_len > out_sz) data_len = out_sz;
    if (data_len > 0) memcpy(out, &rx[body_offset + 4], data_len);
    *out_len = data_len;

    rc->seq = (rc->seq + 1) % 32;
    return 0;
}


static int rc_write_vsfr_u32(rc_usb_t *rc, uint32_t reg, uint32_t value) {
    uint8_t payload[8];
    uint8_t out[32];
    int out_len = 0;

    wr_le32(&payload[0], reg);
    wr_le32(&payload[4], value);

    if (rc_execute(rc, RC_CMD_WR_VIRT_SFR, payload, sizeof(payload), out, sizeof(out), &out_len) != 0) {
        return -1;
    }

    if (out_len < 4) {
        set_error("WR_VIRT_SFR 0x%08x response too short: %d bytes", reg, out_len);
        return -1;
    }

    uint32_t retcode = rd_le32(&out[0]);
    if (retcode != 1) {
        set_error("WR_VIRT_SFR 0x%08x returned retcode=%u", reg, retcode);
        return -1;
    }

    return 0;
}

static int rc_set_local_time(rc_usb_t *rc) {
    uint8_t payload[8];
    uint8_t out[32];
    int out_len = 0;

    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);

    /*
     * Match Python library:
     *   struct.pack('<BBBBBBBB', day, month, year-2000, 0, second, minute, hour, 0)
     */
    payload[0] = (uint8_t)tmv.tm_mday;
    payload[1] = (uint8_t)(tmv.tm_mon + 1);
    payload[2] = (uint8_t)((tmv.tm_year + 1900) - 2000);
    payload[3] = 0;
    payload[4] = (uint8_t)tmv.tm_sec;
    payload[5] = (uint8_t)tmv.tm_min;
    payload[6] = (uint8_t)tmv.tm_hour;
    payload[7] = 0;

    if (rc_execute(rc, RC_CMD_SET_TIME, payload, sizeof(payload), out, sizeof(out), &out_len) != 0) {
        return -1;
    }

    return 0;
}

static int rc_set_exchange(rc_usb_t *rc) {
    uint8_t payload[4] = {0x01, 0xff, 0x12, 0xff};
    uint8_t out[64];
    int out_len = 0;
    return rc_execute(rc, RC_CMD_SET_EXCHANGE, payload, sizeof(payload), out, sizeof(out), &out_len);
}

static int rc_init_exchange(rc_usb_t *rc) {
    if (rc_set_exchange(rc) != 0) {
        log_msg("WARN", "SET_EXCHANGE failed; continuing anyway: %s", g.last_error);
        return -1;
    }

    /*
     * Do the same two init calls the Python library does after SET_EXCHANGE.
     * These are harmless if they fail, but useful for keeping the device's
     * internal timestamped measurement buffer sane.
     */
    if (rc_set_local_time(rc) != 0) {
        log_msg("WARN", "SET_TIME failed; continuing anyway: %s", g.last_error);
    }

    if (rc_write_vsfr_u32(rc, RC_VSFR_DEVICE_TIME, 0) != 0) {
        log_msg("WARN", "DEVICE_TIME reset failed; continuing anyway: %s", g.last_error);
    }

    return 0;
}

static int rc_read_vsfr_u32(rc_usb_t *rc, uint32_t reg, uint32_t *value) {
    uint8_t payload[4];
    uint8_t out[32];
    int out_len = 0;

    wr_le32(payload, reg);

    if (rc_execute(rc, RC_CMD_RD_VIRT_SFR, payload, sizeof(payload), out, sizeof(out), &out_len) != 0) {
        return -1;
    }

    /*
     * RD_VIRT_SFR returns:
     *   uint32 retcode
     *   uint32 value     only when retcode == 1
     *
     * Your logs showed invalid live registers return only retcode 0:
     *   00 00 00 00
     */
    if (out_len < 4) {
        set_error("RD_VIRT_SFR 0x%08x response too short: %d bytes", reg, out_len);
        return -1;
    }

    uint32_t retcode = rd_le32(&out[0]);
    if (retcode != 1) {
        set_error("RD_VIRT_SFR 0x%08x returned retcode=%u", reg, retcode);
        return -1;
    }

    if (out_len < 8) {
        set_error("RD_VIRT_SFR 0x%08x retcode=1 but missing value, response=%d bytes", reg, out_len);
        return -1;
    }

    *value = rd_le32(&out[4]);
    return 0;
}

static int rc_read_vsfr_float(rc_usb_t *rc, uint32_t reg, float *value) {
    uint32_t u;
    if (rc_read_vsfr_u32(rc, reg, &u) != 0) return -1;
    memcpy(value, &u, sizeof(float));
    return 0;
}


static int rc_read_virtual_string_u32(rc_usb_t *rc, uint32_t vs_id, uint8_t *out, int out_sz, int *out_len) {
    uint8_t payload[4];
    uint8_t tmp[8192];
    int tmp_len = 0;

    wr_le32(payload, vs_id);
    if (rc_execute(rc, RC_CMD_RD_VIRT_STRING, payload, sizeof(payload), tmp, sizeof(tmp), &tmp_len) != 0) {
        return -1;
    }

    /*
     * RD_VIRT_STRING returns:
     *   uint32 retcode
     *   uint32 virtual_string_length
     *   byte[] virtual_string_payload
     */
    if (tmp_len < 8) {
        set_error("RD_VIRT_STRING 0x%08x response too short: %d bytes", vs_id, tmp_len);
        return -1;
    }

    uint32_t retcode = rd_le32(&tmp[0]);
    uint32_t vlen = rd_le32(&tmp[4]);
    if (retcode != 1) {
        set_error("RD_VIRT_STRING 0x%08x returned retcode=%u", vs_id, retcode);
        return -1;
    }
    if (vlen > (uint32_t)(tmp_len - 8)) {
        set_error("RD_VIRT_STRING 0x%08x truncated: vlen=%u available=%d", vs_id, vlen, tmp_len - 8);
        return -1;
    }

    int n = (int)vlen;
    if (n > out_sz) n = out_sz;
    if (n > 0) memcpy(out, &tmp[8], n);
    *out_len = n;
    return 0;
}

static int rc_read_spectrum_format(rc_usb_t *rc) {
    uint8_t raw[8192];
    int length = 0;
    if (rc_read_virtual_string_u32(rc, RC_VS_CONFIGURATION, raw, sizeof(raw) - 1, &length) != 0) {
        return -1;
    }
    raw[length] = 0;
    const char key[] = "SpecFormatVersion=";
    char *save = NULL;
    for (char *line = strtok_r((char *)raw, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        if (strncmp(line, key, sizeof(key) - 1) == 0) {
            const char *value = trim(line + sizeof(key) - 1);
            if (strcmp(value, "0") == 0 || strcmp(value, "1") == 0) {
                return value[0] - '0';
            }
            set_error("Unsupported spectrum format: %s", value);
            return -1;
        }
    }
    return 0; // Legacy firmware omits the version and sends uncompressed counts.
}

static bool rc_read_accumulated_spectrum(rc_usb_t *rc, int format, struct rc_spectrum *spectrum) {
    uint8_t payload[8192];
    int length = 0;
    if (rc_read_virtual_string_u32(rc, RC_VS_SPEC_ACCUM, payload, sizeof(payload), &length) != 0) {
        return false;
    }
    if (!rc_decode_spectrum(payload, (size_t)length, format, spectrum)) {
        set_error("Invalid spectrum payload: format=%d length=%d", format, length);
        return false;
    }
    return true;
}

static void rc_poll_spectrum(rc_usb_t *rc, int *format) {
    if (*format < 0) {
        *format = rc_read_spectrum_format(rc);
    }
    struct rc_spectrum spectrum;
    bool ok = *format >= 0 && rc_read_accumulated_spectrum(rc, *format, &spectrum);
    pthread_mutex_lock(&g.lock);
    if (ok) {
        g.spectrum = spectrum;
    }
    g.spectrum_sample_ts = ok ? time(NULL) : 0;
    pthread_mutex_unlock(&g.lock);
    if (!ok) {
        log_msg("WARN", "Spectrum poll failed: %s", g.last_error);
    }
}

static bool rc_reset_measurement(rc_usb_t *rc, uint16_t command, uint32_t id, const char *measurement) {
    // A register reset sends only its ID. A virtual-string reset adds a zero byte length.
    uint8_t payload[8] = {0};
    wr_le32(payload, id);
    int payload_length = command == RC_CMD_WR_VIRT_STRING ? 8 : 4;
    uint8_t reply[32];
    int reply_length = 0;

    if (rc_execute(rc, command, payload, payload_length, reply, sizeof(reply), &reply_length) != 0) {
        log_msg("ERROR", "%s reset acknowledgement unavailable: %s", measurement, g.last_error);
        return false;
    }
    if (reply_length != 4 || rd_le32(reply) != 1) {
        log_msg("ERROR", "%s reset returned an invalid acknowledgement", measurement);
        return false;
    }
    log_msg("INFO", "Device acknowledged %s reset", measurement);
    return true;
}

static int reset_dose_and_spectrum(void) {
    rc_usb_t rc;
    if (rc_usb_open(&rc) != 0) {
        log_msg("ERROR", "Cannot reset RadiaCode: %s", g.last_error);
        return EXIT_FAILURE;
    }
    if (rc_set_exchange(&rc) != 0) {
        log_msg("ERROR", "Cannot initialize USB exchange for reset: %s", g.last_error);
        rc_usb_close(&rc);
        return EXIT_FAILURE;
    }

    int format = rc_read_spectrum_format(&rc);
    if (format < 0) {
        log_msg("ERROR", "Cannot verify spectrum format before reset: %s", g.last_error);
        rc_usb_close(&rc);
        return EXIT_FAILURE;
    }
    bool dose_ok = rc_reset_measurement(&rc, RC_CMD_WR_VIRT_SFR, RC_VSFR_DOSE_RESET, "dose");
    bool spectrum_ok = rc_reset_measurement(&rc, RC_CMD_WR_VIRT_STRING, RC_VS_SPECTRUM, "spectrum");
    if (spectrum_ok) {
        struct rc_spectrum spectrum;
        if (!rc_read_accumulated_spectrum(&rc, format, &spectrum)) {
            log_msg("ERROR", "Cannot verify accumulated spectrum after reset: %s", g.last_error);
            spectrum_ok = false;
        } else if (spectrum.duration_seconds > RC_SPECTRUM_RESET_MAX_DURATION) {
            log_msg("ERROR", "Accumulated spectrum still reports %u seconds after reset",
                    spectrum.duration_seconds);
            spectrum_ok = false;
        } else {
            log_msg("INFO", "Accumulated spectrum verified at %u seconds", spectrum.duration_seconds);
        }
    }
    rc_usb_close(&rc);
    return dose_ok && spectrum_ok ? EXIT_SUCCESS : EXIT_FAILURE;
}

static int rc_read_data_buf(rc_usb_t *rc, uint8_t *out, int out_sz, int *out_len) {
    /*
     * Python library:
     *   data_buf(): r = self.read_request(VS.DATA_BUF)
     * VS.DATA_BUF = 0x100
     *
     * read_request() uses RD_VIRT_STRING. The common payload is the 32-bit
     * virtual string ID. Keep this as its own function so we can adjust if your
     * firmware wants a longer payload.
     */
    return rc_read_virtual_string_u32(rc, RC_VS_DATA_BUF, out, out_sz, out_len);
}

/*
 * Debug-oriented DATA_BUF decoder.
 *
 * This does not try to implement every RadiaCode record type yet. It dumps the
 * record headers and tries a few common real-time layouts. The goal is to lock
 * onto the record containing your screen value, e.g. 0.04-0.05 uSv/h.
 */
static bool rc_try_decode_data_buf_realtime(const uint8_t *buf, int len,
                                            double *cps,
                                            double *dose_rate_usvh,
                                            double *dose_usv) {
    /*
     * DATA_BUF decoder ported to the same record layout used by the public
     * Python cdump/radiacode decoder:
     *
     *   header: <BBBi
     *     uint8  seq
     *     uint8  eid
     *     uint8  gid
     *     int32  ts_offset
     *
     * Important records:
     *
     *   eid=0 gid=0  RealTimeData:
     *     <ffHHHB
     *     count_rate cps
     *     dose_rate R/h
     *     count_rate_err / 10
     *     dose_rate_err / 10
     *     flags
     *     real_time_flags
     *
     *   eid=0 gid=1  RawData:
     *     <ff
     *     count_rate cps
     *     dose_rate R/h
     *
     *   eid=0 gid=3  RareData:
     *     <IfHHH
     *     duration seconds
     *     accumulated dose R
     *     temperature raw, (raw - 2000) / 100 C
     *     charge raw, raw / 100 %
     *     flags
     *
     * Unit conversion used here:
     *   R/h * 10000 = µSv/h
     *   R   * 10000 = µSv
     *
     * This fixes the old byte-scanning heuristic that sometimes found random
     * historical/sample bytes and produced nonsense like 20000 or 40000 µSv/h.
     */

    bool found_rate = false;
    bool found_dose = false;

    double last_cps = 0.0;
    double last_dr_usvh = 0.0;
    double last_dose_usv = 0.0;

    int pos = 0;
    int next_seq = -1;

    if (len <= 0) return false;

    if (cfg.debug) {
        hex_dump_always("DATA_BUF", buf, len);
    }

    while (pos + 7 <= len) {
        int rec_pos = pos;

        uint8_t seq = buf[pos + 0];
        uint8_t eid = buf[pos + 1];
        uint8_t gid = buf[pos + 2];
        int32_t ts_offset = (int32_t)rd_le32(&buf[pos + 3]);
        pos += 7;

        if (next_seq >= 0 && seq != (uint8_t)next_seq) {
            if (cfg.debug) {
                log_msg("WARN",
                        "DATA_BUF sequence jump at %d while processing eid=%u gid=%u: expected=%d got=%u remaining=%d",
                        rec_pos, eid, gid, next_seq, seq, len - rec_pos);
            }
            break;
        }

        next_seq = (seq + 1) & 0xff;

        if (eid == 0 && gid == 0) {
            /* RealTimeData: <ffHHHB> = 15 bytes */
            if (pos + 15 > len) break;

            uint32_t u_count_rate = rd_le32(&buf[pos + 0]);
            uint32_t u_dose_rate = rd_le32(&buf[pos + 4]);
            float f_count_rate = 0.0f;
            float f_dose_rate_r_h = 0.0f;

            memcpy(&f_count_rate, &u_count_rate, sizeof(float));
            memcpy(&f_dose_rate_r_h, &u_dose_rate, sizeof(float));

            uint16_t count_rate_err = (uint16_t)(buf[pos + 8] | (buf[pos + 9] << 8));
            uint16_t dose_rate_err = (uint16_t)(buf[pos + 10] | (buf[pos + 11] << 8));
            uint16_t flags = (uint16_t)(buf[pos + 12] | (buf[pos + 13] << 8));
            uint8_t rt_flags = buf[pos + 14];

            if (isfinite(f_count_rate) && isfinite(f_dose_rate_r_h) &&
                f_count_rate >= 0.0f && f_count_rate < 100000.0f &&
                f_dose_rate_r_h >= 0.0f && f_dose_rate_r_h < 10.0f) {

                last_cps = (double)f_count_rate;
                last_dr_usvh = (double)f_dose_rate_r_h * 10000.0;
                found_rate = true;

                if (cfg.debug) {
                    log_msg("INFO",
                            "DATA_BUF RealTimeData at %d: seq=%u ts=%d cps=%.6f cpm=%.2f dose_rate_R_h=%.9g dose_rate=%.6f uSv/h cr_err=%.1f%% dr_err=%.1f%% flags=0x%04x rt_flags=0x%02x",
                            rec_pos, seq, ts_offset,
                            last_cps, last_cps * 60.0,
                            (double)f_dose_rate_r_h, last_dr_usvh,
                            count_rate_err / 10.0, dose_rate_err / 10.0,
                            flags, rt_flags);
                }
            }

            pos += 15;
        } else if (eid == 0 && gid == 1) {
            /* RawData: <ff> = 8 bytes */
            if (pos + 8 > len) break;

            uint32_t u_count_rate = rd_le32(&buf[pos + 0]);
            uint32_t u_dose_rate = rd_le32(&buf[pos + 4]);
            float f_count_rate = 0.0f;
            float f_dose_rate_r_h = 0.0f;

            memcpy(&f_count_rate, &u_count_rate, sizeof(float));
            memcpy(&f_dose_rate_r_h, &u_dose_rate, sizeof(float));

            if (isfinite(f_count_rate) && isfinite(f_dose_rate_r_h) &&
                f_count_rate >= 0.0f && f_count_rate < 100000.0f &&
                f_dose_rate_r_h >= 0.0f && f_dose_rate_r_h < 10.0f) {

                last_cps = (double)f_count_rate;
                last_dr_usvh = (double)f_dose_rate_r_h * 10000.0;
                found_rate = true;

                if (cfg.debug) {
                    log_msg("INFO",
                            "DATA_BUF RawData at %d: seq=%u ts=%d cps=%.6f cpm=%.2f dose_rate_R_h=%.9g dose_rate=%.6f uSv/h",
                            rec_pos, seq, ts_offset,
                            last_cps, last_cps * 60.0,
                            (double)f_dose_rate_r_h, last_dr_usvh);
                }
            }

            pos += 8;
        } else if (eid == 0 && gid == 2) {
            /* DoseRateDB: <IffHH> = 16 bytes */
            if (pos + 16 > len) break;

            uint32_t count = rd_le32(&buf[pos + 0]);
            uint32_t u_count_rate = rd_le32(&buf[pos + 4]);
            uint32_t u_dose_rate = rd_le32(&buf[pos + 8]);
            float f_count_rate = 0.0f;
            float f_dose_rate_r_h = 0.0f;
            memcpy(&f_count_rate, &u_count_rate, sizeof(float));
            memcpy(&f_dose_rate_r_h, &u_dose_rate, sizeof(float));

            if (cfg.debug) {
                uint16_t dose_rate_err = (uint16_t)(buf[pos + 12] | (buf[pos + 13] << 8));
                uint16_t flags = (uint16_t)(buf[pos + 14] | (buf[pos + 15] << 8));
                log_msg("INFO",
                        "DATA_BUF DoseRateDB at %d: seq=%u count=%u cps=%.6f dose_rate=%.6f uSv/h dr_err=%.1f%% flags=0x%04x",
                        rec_pos, seq, count, (double)f_count_rate,
                        (double)f_dose_rate_r_h * 10000.0,
                        dose_rate_err / 10.0, flags);
            }

            pos += 16;
        } else if (eid == 0 && gid == 3) {
            /* RareData: <IfHHH> = 14 bytes */
            if (pos + 14 > len) break;

            uint32_t duration = rd_le32(&buf[pos + 0]);
            uint32_t u_dose = rd_le32(&buf[pos + 4]);
            float f_dose_r = 0.0f;
            memcpy(&f_dose_r, &u_dose, sizeof(float));

            uint16_t raw_temp = (uint16_t)(buf[pos + 8] | (buf[pos + 9] << 8));
            uint16_t raw_charge = (uint16_t)(buf[pos + 10] | (buf[pos + 11] << 8));
            uint16_t flags = (uint16_t)(buf[pos + 12] | (buf[pos + 13] << 8));

            if (isfinite(f_dose_r) && f_dose_r > 0.0f && f_dose_r < 10000.0f) {
                last_dose_usv = (double)f_dose_r * 10000.0;
                found_dose = true;

                if (cfg.debug) {
                    log_msg("INFO",
                            "DATA_BUF RareData at %d: seq=%u ts=%d duration=%u dose_R=%.9g device_dose=%.4f uSv temp=%.2f C charge=%.2f%% flags=0x%04x",
                            rec_pos, seq, ts_offset, duration,
                            (double)f_dose_r, last_dose_usv,
                            (raw_temp - 2000) / 100.0,
                            raw_charge / 100.0,
                            flags);
                }
            }

            pos += 14;
        } else if (eid == 0 && (gid == 4 || gid == 5)) {
            /* UserData / ScheduleData: <IffHH> = 16 bytes */
            if (pos + 16 > len) break;
            pos += 16;
        } else if (eid == 0 && gid == 6) {
            /* AccelData: <HHH> = 6 bytes */
            if (pos + 6 > len) break;
            pos += 6;
        } else if (eid == 0 && gid == 7) {
            /* Event: <BBH> = 4 bytes */
            if (pos + 4 > len) break;
            pos += 4;
        } else if (eid == 0 && gid == 8) {
            /* RawCountRate: <fH> = 6 bytes */
            if (pos + 6 > len) break;
            pos += 6;
        } else if (eid == 0 && gid == 9) {
            /* RawDoseRate: <fH> = 6 bytes */
            if (pos + 6 > len) break;
            pos += 6;
        } else if (eid == 1 && gid == 1) {
            /* Unknown sample group: <HI> + 8 * samples */
            if (pos + 6 > len) break;
            uint16_t samples_num = (uint16_t)(buf[pos + 0] | (buf[pos + 1] << 8));
            uint32_t smpl_time_ms = rd_le32(&buf[pos + 2]);
            int skip = 6 + 8 * (int)samples_num;
            if (cfg.debug) {
                log_msg("INFO", "DATA_BUF sample group eid=1 gid=1 at %d: samples=%u sample_ms=%u skip=%d",
                        rec_pos, samples_num, smpl_time_ms, skip);
            }
            if (pos + skip > len) break;
            pos += skip;
        } else if (eid == 1 && gid == 2) {
            /* Unknown sample group: <HI> + 16 * samples */
            if (pos + 6 > len) break;
            uint16_t samples_num = (uint16_t)(buf[pos + 0] | (buf[pos + 1] << 8));
            uint32_t smpl_time_ms = rd_le32(&buf[pos + 2]);
            int skip = 6 + 16 * (int)samples_num;
            if (cfg.debug) {
                log_msg("INFO", "DATA_BUF sample group eid=1 gid=2 at %d: samples=%u sample_ms=%u skip=%d",
                        rec_pos, samples_num, smpl_time_ms, skip);
            }
            if (pos + skip > len) break;
            pos += skip;
        } else if (eid == 1 && gid == 3) {
            /* Unknown sample group: <HI> + 14 * samples */
            if (pos + 6 > len) break;
            uint16_t samples_num = (uint16_t)(buf[pos + 0] | (buf[pos + 1] << 8));
            uint32_t smpl_time_ms = rd_le32(&buf[pos + 2]);
            int skip = 6 + 14 * (int)samples_num;
            if (cfg.debug) {
                log_msg("INFO", "DATA_BUF sample group eid=1 gid=3 at %d: samples=%u sample_ms=%u skip=%d",
                        rec_pos, samples_num, smpl_time_ms, skip);
            }
            if (pos + skip > len) break;
            pos += skip;
        } else {
            if (cfg.debug) {
                log_msg("WARN",
                        "DATA_BUF unknown record at %d: seq=%u eid=%u gid=%u ts=%d remaining=%d; stopping decode",
                        rec_pos, seq, eid, gid, ts_offset, len - rec_pos);
            }
            break;
        }
    }

    if (found_rate) {
        *cps = last_cps;
        *dose_rate_usvh = last_dr_usvh;
        if (found_dose) *dose_usv = last_dose_usv;

        if (cfg.debug) {
            log_msg("INFO", "DATA_BUF selected: cps=%.6f cpm=%.2f dose_rate=%.6f uSv/h%s%.4f%s",
                    *cps, *cps * 60.0, *dose_rate_usvh,
                    found_dose ? " dose=" : "",
                    found_dose ? *dose_usv : 0.0,
                    found_dose ? " uSv" : "");
        }

        return true;
    }

    return false;
}

static int rc_read_batch_live(rc_usb_t *rc, double *cps, double *dose_rate_usvh, double *dose_usv, double *temp_c) {
    uint32_t regs[] = {
        RC_VSFR_CPS,
        RC_VSFR_DR_UR_H,
        RC_VSFR_DS_UR,
        RC_VSFR_TEMP_DEGC
    };

    uint8_t payload[4 + sizeof(regs)];
    uint8_t out[128];
    int out_len = 0;

    bool have_cps = false;
    bool have_dr = false;
    bool have_ds = false;
    bool have_temp = false;

    double got_cps = 0.0;
    double got_dr = 0.0;
    double got_ds = 0.0;
    double got_temp = 0.0;

    /*
     * First try the real-time measurement buffer. This is what the public Python
     * library examples use for the live on-screen radiation data.
     */
    {
        uint8_t dbuf[4096];
        int dbuf_len = 0;
        double dcps = 0.0, ddr = 0.0, dds = 0.0;

        if (rc_read_data_buf(rc, dbuf, sizeof(dbuf), &dbuf_len) == 0 && dbuf_len > 0) {
            if (rc_try_decode_data_buf_realtime(dbuf, dbuf_len, &dcps, &ddr, &dds)) {
                /*
                 * Sanity gate: normal background may be ~0.04 uSv/h, but leave
                 * plenty of room for real sources. Reject only obvious parser
                 * corruption such as 20000 or 40000 uSv/h from old byte scans.
                 */
                if (dcps >= 0.0 && dcps < 100000.0 && ddr >= 0.0 && ddr < 1000.0) {
                    got_cps = dcps;
                    got_dr = ddr;
                    if (dds > 0.0 && dds < 100000000.0) {
                        got_ds = dds;
                        have_ds = true;
                    }
                    have_cps = true;
                    have_dr = true;
                } else {
                    log_msg("WARN", "Rejected implausible DATA_BUF decode: cps=%.6f dose_rate=%.6f uSv/h dose=%.6f uSv",
                            dcps, ddr, dds);
                }
            }
        } else if (cfg.debug) {
            log_msg("WARN", "DATA_BUF read failed or empty: %s", g.last_error);
        }
    }

    wr_le32(&payload[0], 4);
    for (int i = 0; i < 4; i++) wr_le32(&payload[4 + i * 4], regs[i]);

    if (rc_execute(rc, RC_CMD_RD_VIRT_SFR_BATCH, payload, sizeof(payload), out, sizeof(out), &out_len) == 0) {
        if (out_len >= 4) {
            /*
             * RD_VIRT_SFR_BATCH response is compact:
             *
             *   uint32 valid_flags
             *   for each requested register where bit i is set:
             *       uint32 raw_value
             *
             * Your log proved this:
             *   08 00 00 00 80 a7 cf 41
             *
             * That is valid_flags=0x08 and one returned value, which is TEMP_degC.
             */
            uint32_t valid_flags = rd_le32(&out[0]);
            int pos = 4;

            if (cfg.debug) {
                log_msg("INFO", "VSFR batch valid_flags=0x%08x out_len=%d", valid_flags, out_len);
            }

            for (int i = 0; i < 4; i++) {
                if ((valid_flags & (1u << i)) == 0) continue;
                if (pos + 4 > out_len) {
                    set_error("VSFR batch truncated at register index %d flags=0x%08x out_len=%d", i, valid_flags, out_len);
                    break;
                }

                uint32_t raw = rd_le32(&out[pos]);
                pos += 4;

                if (regs[i] == RC_VSFR_CPS) {
                    got_cps = (double)raw;
                    have_cps = true;
                } else if (regs[i] == RC_VSFR_DR_UR_H) {
                    got_dr = (double)raw / 100.0;
                    have_dr = true;
                } else if (regs[i] == RC_VSFR_DS_UR) {
                    got_ds = (double)raw / 100.0;
                    have_ds = true;
                } else if (regs[i] == RC_VSFR_TEMP_DEGC) {
                    float f;
                    memcpy(&f, &raw, sizeof(f));
                    got_temp = (double)f;
                    have_temp = true;
                }
            }
        } else {
            set_error("batch VSFR response too short: %d bytes", out_len);
        }
    } else {
        /*
         * Keep going. Some firmware seems picky about batch read validity,
         * but individual RD_VIRT_SFR often still works.
         */
        log_msg("WARN", "Batch VSFR read failed, trying individual reads: %s", g.last_error);
    }

    /*
     * Fallback: try individual register reads for anything that was not returned
     * in the compact batch response.
     */
    if (!have_cps) {
        uint32_t raw;
        if (rc_read_vsfr_u32(rc, RC_VSFR_CPS, &raw) == 0) {
            got_cps = (double)raw;
            have_cps = true;
        } else if (cfg.debug) {
            log_msg("WARN", "CPS individual read failed: %s", g.last_error);
        }
    }

    if (!have_dr) {
        uint32_t raw;
        if (rc_read_vsfr_u32(rc, RC_VSFR_DR_UR_H, &raw) == 0) {
            got_dr = (double)raw / 100.0;
            have_dr = true;
        } else if (cfg.debug) {
            log_msg("WARN", "Dose rate individual read failed: %s", g.last_error);
        }
    }

    if (!have_ds) {
        uint32_t raw;
        if (rc_read_vsfr_u32(rc, RC_VSFR_DS_UR, &raw) == 0) {
            got_ds = (double)raw / 100.0;
            have_ds = true;
        } else if (cfg.debug) {
            log_msg("WARN", "Dose individual read failed: %s", g.last_error);
        }
    }

    if (!have_temp) {
        float f;
        if (rc_read_vsfr_float(rc, RC_VSFR_TEMP_DEGC, &f) == 0) {
            got_temp = (double)f;
            have_temp = true;
        } else if (cfg.debug) {
            log_msg("WARN", "Temperature individual read failed: %s", g.last_error);
        }
    }

    /*
     * Do not fail the whole poll if only some values are valid. Use previous
     * values for anything unavailable. That keeps MQTT/Home Assistant/Prometheus
     * alive instead of reconnect-looping the USB device.
     */
    pthread_mutex_lock(&g.lock);
    if (!have_cps) got_cps = g.cps;
    if (!have_dr) got_dr = g.dose_rate_usvh;
    if (!have_ds) got_ds = g.dose_usv;
    if (!have_temp) got_temp = g.temp_c;
    pthread_mutex_unlock(&g.lock);

    *cps = got_cps;
    *dose_rate_usvh = got_dr;
    *dose_usv = got_ds;
    *temp_c = got_temp;

    if (!have_cps && !have_dr && !have_ds && !have_temp) {
        set_error("no VSFR values could be read");
        return -1;
    }

    return 0;
}

/* ----------------------------- MQTT ----------------------------- */

static void mqtt_on_connect(struct mosquitto *m, void *userdata, int rc) {
    (void)m;
    (void)userdata;

    pthread_mutex_lock(&g.lock);
    g.mqtt_connected = (rc == 0) ? 1 : 0;
    pthread_mutex_unlock(&g.lock);

    if (rc == 0) log_msg("INFO", "MQTT connected");
    else log_msg("ERROR", "MQTT connect failed: %s", mosquitto_connack_string(rc));
}

static void mqtt_on_disconnect(struct mosquitto *m, void *userdata, int rc) {
    (void)m;
    (void)userdata;
    pthread_mutex_lock(&g.lock);
    g.mqtt_connected = 0;
    pthread_mutex_unlock(&g.lock);

    log_msg("WARN", "MQTT disconnected rc=%d", rc);
}

static int mqtt_publish_str(const char *topic, const char *payload, bool retain) {
    if (!mosq) return -1;

    int r = mosquitto_publish(mosq, NULL, topic, (int)strlen(payload), payload, cfg.mqtt_qos, retain);
    if (r != MOSQ_ERR_SUCCESS) {
        pthread_mutex_lock(&g.lock);
        g.publish_errors++;
        pthread_mutex_unlock(&g.lock);
        log_msg("ERROR", "MQTT publish failed topic=%s error=%s", topic, mosquitto_strerror(r));
        return -1;
    }
    return 0;
}

static int mqtt_publish_double(const char *suffix, double v, bool retain) {
    char topic[512], payload[128];
    snprintf(topic, sizeof(topic), "%s/%s", cfg.mqtt_base_topic, suffix);
    snprintf(payload, sizeof(payload), "%.6f", v);
    return mqtt_publish_str(topic, payload, retain);
}

static int mqtt_publish_int(const char *suffix, int v, bool retain) {
    char topic[512], payload[64];
    snprintf(topic, sizeof(topic), "%s/%s", cfg.mqtt_base_topic, suffix);
    snprintf(payload, sizeof(payload), "%d", v);
    return mqtt_publish_str(topic, payload, retain);
}

static void mqtt_publish_homeassistant_sensor(const char *object_id,
                                              const char *name,
                                              const char *state_suffix,
                                              const char *unit,
                                              const char *device_class,
                                              const char *state_class,
                                              const char *icon) {
    char topic[512];
    char state_topic[512];
    char payload[2048];
    char unique_id[256];

    snprintf(unique_id, sizeof(unique_id), "%s_%s", cfg.device_id, object_id);
    snprintf(topic, sizeof(topic), "%s/sensor/%s/%s/config",
             cfg.ha_discovery_prefix, cfg.device_id, object_id);
    snprintf(state_topic, sizeof(state_topic), "%s/%s", cfg.mqtt_base_topic, state_suffix);

    snprintf(payload, sizeof(payload),
        "{"
          "\"name\":\"%s\","
          "\"unique_id\":\"%s\","
          "\"state_topic\":\"%s\","
          "\"availability_topic\":\"%s/availability\","
          "\"payload_available\":\"online\","
          "\"payload_not_available\":\"offline\","
          "\"unit_of_measurement\":\"%s\","
          "%s"
          "%s"
          "%s"
          "\"device\":{"
            "\"identifiers\":[\"%s\"],"
            "\"name\":\"%s\","
            "\"manufacturer\":\"%s\","
            "\"model\":\"%s\""
          "}"
        "}",
        name,
        unique_id,
        state_topic,
        cfg.mqtt_base_topic,
        unit ? unit : "",
        device_class && *device_class ? "\"device_class\":\"" : "",
        device_class && *device_class ? device_class : "",
        device_class && *device_class ? "\"," : "",
        cfg.device_id,
        cfg.device_name,
        cfg.ha_device_manufacturer,
        cfg.ha_device_model
    );

    /*
     * Patch optional state_class/icon into payload with a simpler second pass to keep snprintf readable.
     * Home Assistant ignores missing optional fields, but state_class is useful for graphs.
     */
    if ((state_class && *state_class) || (icon && *icon)) {
        char payload2[2300];
        char insert[512] = "";
        if (state_class && *state_class) {
            snprintf(insert + strlen(insert), sizeof(insert) - strlen(insert),
                     "\"state_class\":\"%s\",", state_class);
        }
        if (icon && *icon) {
            snprintf(insert + strlen(insert), sizeof(insert) - strlen(insert),
                     "\"icon\":\"%s\",", icon);
        }

        const char *device_pos = strstr(payload, "\"device\":");
        if (device_pos) {
            size_t before = (size_t)(device_pos - payload);
            snprintf(payload2, sizeof(payload2), "%.*s%s%s",
                     (int)before, payload, insert, device_pos);
            mqtt_publish_str(topic, payload2, true);
            return;
        }
    }

    mqtt_publish_str(topic, payload, true);
}

static void publish_ha_discovery(void) {
    if (!cfg.ha_enabled) return;

    mqtt_publish_homeassistant_sensor(
        "dose_rate", "Dose Rate", "dose_rate_usvh", "µSv/h",
        "", "measurement", "mdi:radioactive"
    );
    mqtt_publish_homeassistant_sensor(
        "count_rate", "Count Rate", "cps", "cps",
        "", "measurement", "mdi:pulse"
    );
    mqtt_publish_homeassistant_sensor(
        "count_rate_cpm", "Count Rate CPM", "cpm", "cpm",
        "", "measurement", "mdi:pulse"
    );
    mqtt_publish_homeassistant_sensor(
        "accumulated_dose", "Accumulated Dose", "dose_usv", "µSv",
        "", "total_increasing", "mdi:radioactive-circle"
    );
    mqtt_publish_homeassistant_sensor(
        "temperature", "Device Temperature", "temperature_c", "°C",
        "temperature", "measurement", ""
    );
    mqtt_publish_homeassistant_sensor(
        "connected", "Connected", "connected", "",
        "", "measurement", "mdi:usb"
    );

    log_msg("INFO", "Published Home Assistant discovery topics");
}

static int mqtt_init(void) {
    mosquitto_lib_init();

    mosq = mosquitto_new(cfg.mqtt_client_id, true, NULL);
    if (!mosq) {
        set_error("mosquitto_new failed");
        return -1;
    }

    if (cfg.mqtt_username[0] || cfg.mqtt_password[0]) {
        mosquitto_username_pw_set(mosq,
                                  cfg.mqtt_username[0] ? cfg.mqtt_username : NULL,
                                  cfg.mqtt_password[0] ? cfg.mqtt_password : NULL);
    }

    mosquitto_connect_callback_set(mosq, mqtt_on_connect);
    mosquitto_disconnect_callback_set(mosq, mqtt_on_disconnect);

    int r = mosquitto_connect_async(mosq, cfg.mqtt_host, cfg.mqtt_port, 60);
    if (r != MOSQ_ERR_SUCCESS) {
        set_error("mosquitto_connect_async failed: %s", mosquitto_strerror(r));
        return -1;
    }

    r = mosquitto_loop_start(mosq);
    if (r != MOSQ_ERR_SUCCESS) {
        set_error("mosquitto_loop_start failed: %s", mosquitto_strerror(r));
        return -1;
    }

    return 0;
}

static void mqtt_shutdown(void) {
    if (mosq) {
        mosquitto_disconnect(mosq);
        mosquitto_loop_stop(mosq, true);
        mosquitto_destroy(mosq);
        mosq = NULL;
    }
    mosquitto_lib_cleanup();
}

/* ----------------------------- Prometheus exporter ----------------------------- */

static bool append_spectrum_metrics(char *body, size_t capacity, const metrics_t *m) {
    if (m->spectrum_sample_ts == 0 || !m->connected) {
        return true;
    }
    const struct rc_spectrum *spectrum = &m->spectrum;
    int written = snprintf(
        body, capacity,
        "# HELP radiacode_spectrum_duration_seconds Acquisition duration of the accumulated spectrum.\n"
        "# TYPE radiacode_spectrum_duration_seconds gauge\n"
        "radiacode_spectrum_duration_seconds{device=\"%s\"} %u\n"
        "# HELP radiacode_spectrum_sample_timestamp_seconds Time the spectrum was read from USB.\n"
        "# TYPE radiacode_spectrum_sample_timestamp_seconds gauge\n"
        "radiacode_spectrum_sample_timestamp_seconds{device=\"%s\"} %ld\n"
        "# HELP radiacode_spectrum_channel_counts Accumulated counts by calibrated energy channel.\n"
        "# TYPE radiacode_spectrum_channel_counts gauge\n",
        cfg.device_id, spectrum->duration_seconds, cfg.device_id, (long)m->spectrum_sample_ts);
    if (written < 0 || (size_t)written >= capacity) {
        return false;
    }
    size_t used = (size_t)written;
    for (size_t channel = 0; channel + 1 < spectrum->channels; channel++) {
        double x = (double)channel;
        double energy =
            spectrum->calibration[0] + x * (spectrum->calibration[1] + x * spectrum->calibration[2]);
        written = snprintf(
            body + used, capacity - used,
            "radiacode_spectrum_channel_counts{device=\"%s\",channel=\"%zu\",energy_kev=\"%.6f\"} %u\n",
            cfg.device_id, channel, energy, spectrum->counts[channel]);
        if (written < 0 || (size_t)written >= capacity - used) {
            return false;
        }
        used += (size_t)written;
    }
    // The final channel is hardware underflow/overflow, so it has no energy coordinate.
    written =
        snprintf(body + used, capacity - used,
                 "# HELP radiacode_spectrum_overflow_counts Accumulated hardware underflow/overflow counts.\n"
                 "# TYPE radiacode_spectrum_overflow_counts gauge\n"
                 "radiacode_spectrum_overflow_counts{device=\"%s\"} %u\n",
                 cfg.device_id, spectrum->counts[spectrum->channels - 1]);
    return written >= 0 && (size_t)written < capacity - used;
}

static enum MHD_Result http_handler(void *cls,
                                    struct MHD_Connection *connection,
                                    const char *url,
                                    const char *method,
                                    const char *version,
                                    const char *upload_data,
                                    size_t *upload_data_size,
                                    void **con_cls) {
    (void)cls;
    (void)version;
    (void)upload_data;
    (void)upload_data_size;
    (void)con_cls;

    if (strcmp(method, "GET") != 0) {
        const char *msg = "method not allowed\n";
        struct MHD_Response *resp = MHD_create_response_from_buffer(strlen(msg), (void *)msg, MHD_RESPMEM_PERSISTENT);
        enum MHD_Result ret = MHD_queue_response(connection, MHD_HTTP_METHOD_NOT_ALLOWED, resp);
        MHD_destroy_response(resp);
        return ret;
    }

    if (strcmp(url, "/") != 0 && strcmp(url, "/metrics") != 0) {
        const char *msg = "not found\n";
        struct MHD_Response *resp = MHD_create_response_from_buffer(strlen(msg), (void *)msg, MHD_RESPMEM_PERSISTENT);
        enum MHD_Result ret = MHD_queue_response(connection, MHD_HTTP_NOT_FOUND, resp);
        MHD_destroy_response(resp);
        return ret;
    }

    metrics_t m;
    pthread_mutex_lock(&g.lock);
    m = g;
    pthread_mutex_unlock(&g.lock);

    time_t now = time(NULL);
    char body[4096];

    snprintf(body, sizeof(body),
        "# HELP radiacode_connected USB device connection state, 1 connected, 0 disconnected.\n"
        "# TYPE radiacode_connected gauge\n"
        "radiacode_connected{device=\"%s\"} %d\n"
        "# HELP radiacode_mqtt_connected MQTT connection state, 1 connected, 0 disconnected.\n"
        "# TYPE radiacode_mqtt_connected gauge\n"
        "radiacode_mqtt_connected{device=\"%s\"} %d\n"
        "# HELP radiacode_count_rate_cps Count rate in counts per second.\n"
        "# TYPE radiacode_count_rate_cps gauge\n"
        "radiacode_count_rate_cps{device=\"%s\"} %.6f\n"
        "# HELP radiacode_count_rate_cpm Count rate in counts per minute.\n"
        "# TYPE radiacode_count_rate_cpm gauge\n"
        "radiacode_count_rate_cpm{device=\"%s\"} %.6f\n"
        "# HELP radiacode_dose_rate_usvh Dose rate in microsieverts per hour.\n"
        "# TYPE radiacode_dose_rate_usvh gauge\n"
        "radiacode_dose_rate_usvh{device=\"%s\"} %.6f\n"
        "# HELP radiacode_accumulated_dose_usv Accumulated dose in microsieverts.\n"
        "# TYPE radiacode_accumulated_dose_usv gauge\n"
        "radiacode_accumulated_dose_usv{device=\"%s\"} %.6f\n"
        "# HELP radiacode_temperature_celsius Device temperature in Celsius.\n"
        "# TYPE radiacode_temperature_celsius gauge\n"
        "radiacode_temperature_celsius{device=\"%s\"} %.6f\n"
        "# HELP radiacode_last_poll_timestamp_seconds Last successful poll UNIX timestamp.\n"
        "# TYPE radiacode_last_poll_timestamp_seconds gauge\n"
        "radiacode_last_poll_timestamp_seconds{device=\"%s\"} %ld\n"
        "# HELP radiacode_uptime_seconds Exporter uptime in seconds.\n"
        "# TYPE radiacode_uptime_seconds counter\n"
        "radiacode_uptime_seconds{device=\"%s\"} %ld\n"
        "# HELP radiacode_poll_errors_total Total poll errors.\n"
        "# TYPE radiacode_poll_errors_total counter\n"
        "radiacode_poll_errors_total{device=\"%s\"} %d\n"
        "# HELP radiacode_mqtt_publish_errors_total Total MQTT publish errors.\n"
        "# TYPE radiacode_mqtt_publish_errors_total counter\n"
        "radiacode_mqtt_publish_errors_total{device=\"%s\"} %d\n",
        cfg.device_id, m.connected,
        cfg.device_id, m.mqtt_connected,
        cfg.device_id, m.cps,
        cfg.device_id, m.cps * 60.0,
        cfg.device_id, m.dose_rate_usvh,
        cfg.device_id, m.dose_usv,
        cfg.device_id, m.temp_c,
        cfg.device_id, (long)m.last_poll_ts,
        cfg.device_id, (long)(now - m.start_ts),
        cfg.device_id, m.poll_errors,
        cfg.device_id, m.publish_errors
    );

    size_t scalar_length = strlen(body);
    struct MHD_Response *resp;
    if (m.spectrum_sample_ts != 0 && m.connected) {
        size_t capacity = scalar_length + 1024 + m.spectrum.channels * (sizeof(cfg.device_id) + 160);
        char *combined = malloc(capacity);
        if (!combined) {
            return MHD_NO;
        }
        memcpy(combined, body, scalar_length + 1);
        if (!append_spectrum_metrics(combined + scalar_length, capacity - scalar_length, &m)) {
            free(combined);
            return MHD_NO;
        }
        resp = MHD_create_response_from_buffer(strlen(combined), combined, MHD_RESPMEM_MUST_FREE);
        if (!resp) {
            free(combined);
        }
    } else {
        resp = MHD_create_response_from_buffer(scalar_length, body, MHD_RESPMEM_MUST_COPY);
    }
    if (!resp) {
        return MHD_NO;
    }
    MHD_add_response_header(resp, "Content-Type", "text/plain; version=0.0.4; charset=utf-8");
    enum MHD_Result ret = MHD_queue_response(connection, MHD_HTTP_OK, resp);
    MHD_destroy_response(resp);
    return ret;
}

static int exporter_start(void) {
    if (!cfg.exporter_enabled) return 0;

    httpd = MHD_start_daemon(MHD_USE_INTERNAL_POLLING_THREAD,
                             (uint16_t)cfg.exporter_port,
                             NULL,
                             NULL,
                             &http_handler,
                             NULL,
                             MHD_OPTION_END);
    if (!httpd) {
        set_error("MHD_start_daemon failed on port %d", cfg.exporter_port);
        return -1;
    }

    log_msg("INFO", "Prometheus exporter listening on %s:%d/metrics",
            cfg.exporter_listen, cfg.exporter_port);
    return 0;
}

static void exporter_stop(void) {
    if (httpd) {
        MHD_stop_daemon(httpd);
        httpd = NULL;
    }
}

/* ----------------------------- Main loop ----------------------------- */

static void publish_current_metrics(void) {
    metrics_t m;

    pthread_mutex_lock(&g.lock);
    m = g;
    pthread_mutex_unlock(&g.lock);

    mqtt_publish_double("cps", m.cps, cfg.mqtt_retain);
    mqtt_publish_double("cpm", m.cps * 60.0, cfg.mqtt_retain);
    mqtt_publish_double("dose_rate_usvh", m.dose_rate_usvh, cfg.mqtt_retain);
    mqtt_publish_double("dose_usv", m.dose_usv, cfg.mqtt_retain);
    mqtt_publish_double("temperature_c", m.temp_c, cfg.mqtt_retain);
    mqtt_publish_int("connected", m.connected, cfg.mqtt_retain);

    char av_topic[512];
    snprintf(av_topic, sizeof(av_topic), "%s/availability", cfg.mqtt_base_topic);
    mqtt_publish_str(av_topic, m.connected ? "online" : "offline", true);
}

static void mark_connected(int connected) {
    pthread_mutex_lock(&g.lock);
    g.connected = connected;
    pthread_mutex_unlock(&g.lock);
}

static void signal_handler(int sig) {
    (void)sig;
    running = 0;
}

static void usage(const char *argv0) {
    fprintf(stderr, "Usage: %s [-c /path/to/config.ini] [--reset-dose-and-spectrum]\n", argv0);
}

int main(int argc, char **argv) {
    const char *config_path = "./config.ini";
    static const struct option options[] = {{"reset-dose-and-spectrum", no_argument, NULL, 'R'}, {0}};
    bool reset = false;
    int opt;

    while ((opt = getopt_long(argc, argv, "c:h", options, NULL)) != -1) {
        switch (opt) {
            case 'c': config_path = optarg; break;
            case 'R':
                reset = true;
                break;
            case 'h':
            default:
                usage(argv[0]);
                return opt == 'h' ? 0 : 1;
        }
    }

    int config_result = load_config(config_path);
    if (reset) {
        if (config_result != 0 || optind != argc) {
            log_msg("ERROR", "Reset requires a readable configuration and no positional arguments");
            return EXIT_FAILURE;
        }
        return reset_dose_and_spectrum();
    }

    g.start_ts = time(NULL);

    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);

    log_msg("INFO", "Starting %s device_id=%s", cfg.device_name, cfg.device_id);

    if (mqtt_init() != 0) {
        log_msg("ERROR", "MQTT init failed: %s", g.last_error);
        /* Continue: exporter still useful. */
    }

    if (exporter_start() != 0) {
        log_msg("ERROR", "Exporter start failed: %s", g.last_error);
    }

    sleep(1);
    publish_ha_discovery();

    rc_usb_t rc;
    bool usb_open = false;
    int spectrum_format = -1;
    time_t next_spectrum_poll = 0;
    memset(&rc, 0, sizeof(rc));

    while (running) {
        if (!usb_open) {
            if (rc_usb_open(&rc) == 0) {
                usb_open = true;
                spectrum_format = -1;
                next_spectrum_poll = 0;
                mark_connected(1);
                rc_init_exchange(&rc);
            } else {
                mark_connected(0);
                pthread_mutex_lock(&g.lock);
                g.poll_errors++;
                pthread_mutex_unlock(&g.lock);
                log_msg("ERROR", "USB open failed: %s", g.last_error);
                publish_current_metrics();
                sleep(cfg.poll_interval_seconds);
                continue;
            }
        }

        double cps = 0, dose_rate_usvh = 0, dose_usv = 0, temp_c = 0;
        if (rc_read_batch_live(&rc, &cps, &dose_rate_usvh, &dose_usv, &temp_c) == 0) {
            pthread_mutex_lock(&g.lock);
            g.cps = cps;
            g.dose_rate_usvh = dose_rate_usvh;
            g.dose_usv = dose_usv;
            g.temp_c = temp_c;
            g.connected = 1;
            g.last_usb_ok = 1;
            g.last_poll_ts = time(NULL);
            g.last_error[0] = 0;
            pthread_mutex_unlock(&g.lock);

            log_msg("INFO", "CPS=%.2f CPM=%.1f DoseRate=%.4f uSv/h Dose=%.4f uSv Temp=%.2f C",
                    cps, cps * 60.0, dose_rate_usvh, dose_usv, temp_c);

            publish_current_metrics();

            struct timespec monotonic;
            if (cfg.exporter_enabled && cfg.spectrum_enabled &&
                clock_gettime(CLOCK_MONOTONIC, &monotonic) == 0 && monotonic.tv_sec >= next_spectrum_poll) {
                rc_poll_spectrum(&rc, &spectrum_format);
                next_spectrum_poll = monotonic.tv_sec + RC_SPECTRUM_INTERVAL_SECONDS;
            }
        } else {
            pthread_mutex_lock(&g.lock);
            g.connected = 0;
            g.last_usb_ok = 0;
            g.poll_errors++;
            g.spectrum_sample_ts = 0;
            pthread_mutex_unlock(&g.lock);

            log_msg("ERROR", "Poll failed: %s", g.last_error);
            publish_current_metrics();

            rc_usb_close(&rc);
            usb_open = false;
        }

        for (int i = 0; i < cfg.poll_interval_seconds && running; i++) sleep(1);
    }

    log_msg("INFO", "Shutting down");

    if (usb_open) rc_usb_close(&rc);

    char av_topic[512];
    snprintf(av_topic, sizeof(av_topic), "%s/availability", cfg.mqtt_base_topic);
    mqtt_publish_str(av_topic, "offline", true);

    exporter_stop();
    mqtt_shutdown();

    return 0;
}
