CC ?= gcc
PKG_CONFIG ?= pkg-config

TARGET := radicode-exporter
SRC := src/radicode-exporter.c src/spectrum.c

CFLAGS ?= -O2 -Wall -Wextra
LIBS := $(shell $(PKG_CONFIG) --cflags --libs libusb-1.0 libmosquitto libmicrohttpd) -lpthread

.PHONY: all check clean install uninstall

all: $(TARGET)

$(TARGET): $(SRC) src/spectrum.h
	$(CC) $(CFLAGS) -o $(TARGET) $(SRC) $(LIBS)

tests/spectrum-test: tests/spectrum-test.c src/spectrum.c src/spectrum.h
	$(CC) $(CFLAGS) -Isrc -o $@ tests/spectrum-test.c src/spectrum.c

check: tests/spectrum-test
	./tests/spectrum-test

clean:
	rm -f $(TARGET) tests/spectrum-test

install: $(TARGET)
	install -m 0755 $(TARGET) /usr/local/bin/$(TARGET)
	install -d /etc/radicode-exporter
	@if [ ! -f /etc/radicode-exporter/config.ini ]; then \
		install -m 0644 config.ini.example /etc/radicode-exporter/config.ini; \
	fi
	install -m 0644 systemd/radicode-exporter.service /etc/systemd/system/radicode-exporter.service
	install -m 0644 udev/99-radiacode.rules /etc/udev/rules.d/99-radiacode.rules
	systemctl daemon-reload || true
	udevadm control --reload-rules || true

uninstall:
	systemctl disable --now radicode-exporter || true
	rm -f /usr/local/bin/$(TARGET)
	rm -f /etc/systemd/system/radicode-exporter.service
	rm -f /etc/udev/rules.d/99-radiacode.rules
	systemctl daemon-reload || true
	udevadm control --reload-rules || true
