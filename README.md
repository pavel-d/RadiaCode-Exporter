# Radicode-Exporter

**Radicode-Exporter** is a Linux USB daemon for RadiaCode 10x radiation detectors, tested with a **RadiaCode 103**. It reads live radiation data from the device, publishes it to MQTT, optionally announces sensors to Home Assistant using MQTT Discovery, and exposes a Prometheus `/metrics` endpoint.

Author: **Richard Cornwell**  
Email: **rcp@techtoknow.net**  
License: **GPL-3.0-or-later**

> Project name: `Radicode-Exporter`  
> Device family: `RadiaCode 10x`

---

## What it does

Radicode-Exporter runs as a small C service and provides:

- USB polling for RadiaCode devices using `libusb`
- Live count rate in **CPS** and **CPM**
- Live dose rate in **µSv/h**
- Device-reported accumulated dose in **µSv**
- Device temperature in **°C**
- MQTT publishing
- Home Assistant MQTT Discovery
- Prometheus metrics endpoint
- Optional systemd service deployment
- udev rule for non-root USB access

The RadiaCode USB interface is **not serial**. It appears as a vendor-specific USB device with bulk endpoints, commonly:

```text
VID:PID = 0483:f123
OUT endpoint = 0x01
IN endpoint  = 0x81
```

Radicode-Exporter talks to the device using the RadiaCode USB command protocol and reads live measurement records from `VS.DATA_BUF`.

---

## Current status

Known working live values:

```text
CPS
CPM
Dose rate, µSv/h
Device accumulated dose, µSv
Device temperature, °C
```

Example output:

```text
CPS=3.01 CPM=180.7 DoseRate=0.0519 uSv/h Dose=0.0100 uSv Temp=27.45 C
```

`Dose` is the **device-reported accumulated dose**. On a freshly reset detector, it may stay at `0.0000 µSv` until the device emits a non-zero `RareData` record.

---

## Dependencies

Debian / Ubuntu / Raspberry Pi OS:

```bash
sudo apt update
sudo apt install -y build-essential pkg-config libusb-1.0-0-dev libmosquitto-dev libmicrohttpd-dev
```

Optional testing tools:

```bash
sudo apt install -y mosquitto-clients curl
```

---

## Build

Using the included Makefile:

```bash
make
```

Manual build:

```bash
gcc -O2 -Wall -Wextra -o radicode-exporter src/radicode-exporter.c \
  $(pkg-config --cflags --libs libusb-1.0 libmosquitto libmicrohttpd) -lpthread
```

Clean build files:

```bash
make clean
```

---

## Quick test

Plug in the RadiaCode device, then run:

```bash
sudo ./radicode-exporter -c ./config.ini
```

In another terminal:

```bash
curl http://127.0.0.1:9788/metrics
```

To watch MQTT:

```bash
mosquitto_sub -h 127.0.0.1 -t 'radiacode/103/#' -v
```

---

## Configuration

Copy the example config:

```bash
cp config.ini.example config.ini
nano config.ini
```

### `[device]`

| Setting | Default | Description |
|---|---:|---|
| `name` | `RadiaCode 103` | Friendly device name used in logs and Home Assistant. |
| `id` | `radiacode_103` | Stable slug used for Home Assistant unique IDs and Prometheus labels. |
| `usb_serial` | empty | Reserved for multiple-device support. Leave blank for one detector. |
| `poll_interval_seconds` | `4` | How often to poll the detector. |
| `usb_timeout_ms` | `3000` | USB read/write timeout. |
| `debug` | `false` | Enables raw USB and DATA_BUF debug logging. |

### `[mqtt]`

| Setting | Default | Description |
|---|---:|---|
| `host` | `127.0.0.1` | MQTT broker hostname or IP. |
| `port` | `1883` | MQTT broker port. |
| `username` | empty | MQTT username. |
| `password` | empty | MQTT password. |
| `client_id` | `radicode-exporter` | MQTT client ID. |
| `base_topic` | `radiacode/103` | Root MQTT topic. |
| `retain` | `true` | Retain published sensor states. |
| `qos` | `0` | MQTT QoS level. |

### `[homeassistant]`

| Setting | Default | Description |
|---|---:|---|
| `enabled` | `true` | Publish MQTT Discovery config. |
| `discovery_prefix` | `homeassistant` | Home Assistant discovery prefix. |
| `manufacturer` | `RadiaCode` | Device manufacturer. |
| `model` | `RadiaCode 103` | Device model. |

### `[exporter]`

| Setting | Default | Description |
|---|---:|---|
| `enabled` | `true` | Enables Prometheus metrics endpoint. |
| `listen` | `0.0.0.0` | Listen address. Current C implementation binds by port. |
| `port` | `9788` | Prometheus HTTP port. |

---

## MQTT topics

With the default `base_topic = radiacode/103`:

```text
radiacode/103/cps
radiacode/103/cpm
radiacode/103/dose_rate_usvh
radiacode/103/dose_usv
radiacode/103/temperature_c
radiacode/103/connected
radiacode/103/availability
```

Example:

```text
radiacode/103/cpm 180.700000
radiacode/103/dose_rate_usvh 0.051900
radiacode/103/dose_usv 0.010000
radiacode/103/temperature_c 27.450000
radiacode/103/availability online
```

---

## Home Assistant

Enable MQTT in Home Assistant, then set:

```ini
[homeassistant]
enabled = true
discovery_prefix = homeassistant
```

Discovery topics are published under:

```text
homeassistant/sensor/<device_id>/...
```

The exporter creates sensors for:

- Dose Rate
- Count Rate CPS
- Count Rate CPM
- Accumulated Dose
- Device Temperature
- Connected

If entities do not appear, check:

```bash
mosquitto_sub -h <broker> -t 'homeassistant/sensor/#' -v
```

---

## Prometheus

Default endpoint:

```text
http://HOST:9788/metrics
```

Example scrape config:

```yaml
scrape_configs:
  - job_name: radicode_exporter
    static_configs:
      - targets: ['radicode-host:9788']
```

Example metrics:

```text
radiacode_connected{device="radiacode_103"} 1
radiacode_count_rate_cps{device="radiacode_103"} 3.010000
radiacode_count_rate_cpm{device="radiacode_103"} 180.700000
radiacode_dose_rate_usvh{device="radiacode_103"} 0.051900
radiacode_accumulated_dose_usv{device="radiacode_103"} 0.010000
radiacode_temperature_celsius{device="radiacode_103"} 27.450000
```

---

## Install as a service

Build and install:

```bash
make
sudo install -m 0755 radicode-exporter /usr/local/bin/radicode-exporter
```

Create service user and group:

```bash
sudo groupadd --system radicode || true
sudo useradd --system --no-create-home --gid radicode radicode || true
```

Install config:

```bash
sudo mkdir -p /etc/radicode-exporter
sudo install -m 0640 -o root -g radicode config.ini.example /etc/radicode-exporter/config.ini
sudo nano /etc/radicode-exporter/config.ini
```

Install udev rule:

```bash
sudo install -m 0644 udev/99-radiacode.rules /etc/udev/rules.d/99-radiacode.rules
sudo udevadm control --reload-rules
sudo udevadm trigger
```

Unplug/replug the RadiaCode device after installing the udev rule.

Install systemd service:

```bash
sudo install -m 0644 systemd/radicode-exporter.service /etc/systemd/system/radicode-exporter.service
sudo systemctl daemon-reload
sudo systemctl enable --now radicode-exporter
```

Check logs:

```bash
journalctl -u radicode-exporter -f
```

---

## Troubleshooting

### Device not found

Check USB:

```bash
lsusb -d 0483:f123
```

Expected:

```text
STMicroelectronics RadiaCode-103
```

### Permission denied

Install the udev rule and add your user to the group:

```bash
sudo usermod -aG radicode $USER
```

Then log out/in or reboot.

### Stale USB data / response mismatch

If the previous exporter was killed while reading a large DATA_BUF response, stale USB packets may remain briefly queued. The exporter flushes old USB input at startup and after timeouts. If problems persist:

```bash
sudo systemctl stop radicode-exporter
unplug the RadiaCode
plug it back in
sudo systemctl start radicode-exporter
```

### Dose stays zero

The device accumulated dose is emitted through a `RareData` record, which may not appear every poll. If the device was reset, zero is valid until dose accumulates.

### Dose rate looks too high

Turn on debug:

```ini
[device]
debug = true
```

Then watch for:

```text
DATA_BUF RealTimeData
DATA_BUF RawData
DATA_BUF RareData
```

The live dose rate is decoded from RadiaCode DATA_BUF records using:

```text
dose_rate_usvh = dose_rate_R_per_h * 10000
```

---

## Repository layout

```text
Radicode-Exporter/
├── README.md
├── LICENSE
├── CHANGELOG.md
├── Makefile
├── config.ini.example
├── .gitignore
├── src/
│   └── radicode-exporter.c
├── systemd/
│   └── radicode-exporter.service
├── udev/
│   └── 99-radiacode.rules
└── docs/
    └── protocol-notes.md
```

---

## License

GPL-3.0-or-later. See `LICENSE`.
