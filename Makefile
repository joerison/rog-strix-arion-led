LIBUSB_PREFIX := $(shell brew --prefix libusb)

CFLAGS := -O2 -Wall -Wextra -I$(LIBUSB_PREFIX)/include/libusb-1.0
# libusb entra estática para o binário não depender do Homebrew depois de instalado.
LDLIBS := $(LIBUSB_PREFIX)/lib/libusb-1.0.a -framework IOKit -framework CoreFoundation -framework Security

arion-led: arion-led.c
	$(CC) $(CFLAGS) $< -o $@ $(LDLIBS)

install: arion-led
	install -m 755 arion-led /usr/local/bin/arion-led

clean:
	rm -f arion-led

.PHONY: install clean
