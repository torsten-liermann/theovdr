CC ?= gcc
CFLAGS ?= -O2 -fPIC -Wall -Wextra -Wshadow -std=gnu11
LDFLAGS ?= -Wl,--build-id=none

HEADERS := avr_proto.h avr_watchdog.h key_decode.h lirc_srv.h record_led.h reel_keys.h wake_srv.h

.PHONY: all clean

all: avgpanel

avgpanel: avgpanel.c $(HEADERS)
	$(CC) $(CFLAGS) avgpanel.c $(LDFLAGS) -o $@

clean:
	rm -f avgpanel
