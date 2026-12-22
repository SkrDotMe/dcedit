CC      ?= cc
CFLAGS  ?= -O2
PREFIX  ?= /usr/local
MAN      = $(PREFIX)/share/man/man1
BASH_DIR = $(PREFIX)/share/bash-completion/completions
ZSH_DIR  = $(PREFIX)/share/zsh/site-functions
WARN     = -Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes

ALL_CFLAGS  = -std=gnu11 $(WARN) -fstack-protector-strong $(CFLAGS)
ALL_LDFLAGS = -Wl,-z,relro,-z,now $(LDFLAGS)

dcedit: dcedit.c dckit.h
	$(CC) $(CPPFLAGS) $(ALL_CFLAGS) $(ALL_LDFLAGS) -o $@ $<

# One file that runs on any Linux with the same processor architecture.
static: dcedit.c dckit.h
	$(CC) $(CPPFLAGS) $(ALL_CFLAGS) $(ALL_LDFLAGS) -static -s -o dcedit-static $<

# Build with memory and undefined-behaviour checks, for testing.
debug: dcedit.c dckit.h
	$(CC) -std=gnu11 $(WARN) -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined \
		-fno-omit-frame-pointer -o dcedit-debug $<

test: debug
	python3 tests/test_dcedit.py ./dcedit-debug

install: dcedit
	install -Dm755 dcedit $(DESTDIR)$(PREFIX)/bin/dcedit
	install -Dm644 dcedit.1 $(DESTDIR)$(MAN)/dcedit.1
	install -Dm644 completions/dcedit.bash $(DESTDIR)$(BASH_DIR)/dcedit
	install -Dm644 completions/_dcedit $(DESTDIR)$(ZSH_DIR)/_dcedit

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/dcedit $(DESTDIR)$(MAN)/dcedit.1 \
		$(DESTDIR)$(BASH_DIR)/dcedit $(DESTDIR)$(ZSH_DIR)/_dcedit

clean:
	rm -f dcedit dcedit-static dcedit-debug

.PHONY: static debug test install uninstall clean
