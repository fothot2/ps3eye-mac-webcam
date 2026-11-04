LIBUSB_PREFIX ?= $(shell brew --prefix libusb 2>/dev/null || echo /opt/homebrew)
CFLAGS ?= -O2 -Wall -Wextra
FRAMEWORKS = -framework CoreMediaIO -framework CoreMedia -framework CoreVideo -framework CoreFoundation -framework Accelerate

capture: capture.c
	$(CC) $(CFLAGS) -o $@ $< -I$(LIBUSB_PREFIX)/include/libusb-1.0 -L$(LIBUSB_PREFIX)/lib -lusb-1.0 $(FRAMEWORKS)

vcam_probe: tools/vcam_probe.swift
	swiftc -O -o $@ $<

test: capture
	./capture --selftest

clean:
	rm -f capture vcam_probe *.ppm *.png

.PHONY: test clean
