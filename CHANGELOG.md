# Changelog

## 1.0.0 - 2026-05-12

Initial GitHub-ready release.

### Added

- USB polling for RadiaCode 10x devices through libusb.
- Live DATA_BUF decoder for CPS, CPM, dose rate, device accumulated dose, and temperature.
- MQTT publishing.
- Home Assistant MQTT Discovery.
- Prometheus `/metrics` exporter.
- Configurable `config.ini`.
- systemd service file.
- udev rule for non-root USB access.
- GPL-3.0-or-later licensing.
