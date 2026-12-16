CC      ?= cc
CFLAGS  ?= -O2
PREFIX  ?= /usr/local
WARN     = -Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes

ALL_CFLAGS  = -std=gnu11 $(WARN) -fstack-protector-strong $(CFLAGS)
ALL_LDFLAGS = -Wl,-z,relro,-z,now $(LDFLAGS)

dcedit: dcedit.c
	$(CC) $(CPPFLAGS) $(ALL_CFLAGS) $(ALL_LDFLAGS) -o $@ $<

# One file that runs on any Linux with the same processor architecture.
static: dcedit.c
	$(CC) $(CPPFLAGS) $(ALL_CFLAGS) $(ALL_LDFLAGS) -static -s -o dcedit-static $<

# Build with memory and undefined-behaviour checks, for testing.
debug: dcedit.c
	$(CC) -std=gnu11 $(WARN) -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined \
		-fno-omit-frame-pointer -o dcedit-debug $<

test: debug
	python3 tests/test_dcedit.py ./dcedit-debug

install: dcedit
	install -Dm755 dcedit $(DESTDIR)$(PREFIX)/bin/dcedit

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/dcedit

clean:
	rm -f dcedit dcedit-static dcedit-debug

.PHONY: static debug test install uninstall clean
