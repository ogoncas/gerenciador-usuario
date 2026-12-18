CC       ?= gcc
CFLAGS   ?= -O2 -Wall -Wextra -Wno-unused-parameter
PKGS      = gtk+-3.0
PREFIX   ?= /usr/local
BIN       = gerenciador-usuario

all: $(BIN)

$(BIN): gerenciador-usuario.c
	$(CC) $(CFLAGS) -o $@ $< $(shell pkg-config --cflags --libs $(PKGS)) -lm

install: $(BIN)
	install -Dm755 $(BIN) $(DESTDIR)$(PREFIX)/bin/$(BIN)
	install -Dm644 gerenciador-usuario.desktop $(DESTDIR)$(PREFIX)/share/applications/gerenciador-usuario.desktop

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/$(BIN)
	rm -f $(DESTDIR)$(PREFIX)/share/applications/gerenciador-usuario.desktop

clean:
	rm -f $(BIN)

.PHONY: all install uninstall clean
