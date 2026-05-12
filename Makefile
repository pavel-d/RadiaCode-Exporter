CC ?= gcc
PKG_CONFIG ?= pkg-config

TARGET := radicode-exporter
SRC := src/radicode-exporter.c

CFLAGS ?= -O2 -Wall -Wextra
LIBS := $(shell $(PKG_CONFIG) --cflags --libs libusb-1.0 libmosquitto libmicrohttpd) -lpthread

.PHONY: all clean install uninstall

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $(TARGET) $(SRC) $(LIBS)

clean:
	rm -f $(TARGET)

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
