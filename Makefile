CC       ?= gcc
CFLAGS   ?= -O2 -Wall -Wextra -Wno-unused-parameter
PKGS      = gtk+-3.0
PREFIX   ?= /usr/local
BIN       = gerenciador-usuario
AVATARDIR = $(PREFIX)/share/gerenciador-usuario/avatars

all: $(BIN)

$(BIN): gerenciador-usuario.c
	$(CC) $(CFLAGS) -o $@ $< $(shell pkg-config --cflags --libs $(PKGS)) -lm

install: $(BIN)
	install -Dm755 $(BIN) $(DESTDIR)$(PREFIX)/bin/$(BIN)
	install -Dm644 gerenciador-usuario.desktop $(DESTDIR)$(PREFIX)/share/applications/gerenciador-usuario.desktop
	install -d $(DESTDIR)$(AVATARDIR)
	if [ -d avatars ]; then find avatars -maxdepth 1 -type f -exec install -m644 -t $(DESTDIR)$(AVATARDIR) {} +; fi

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/$(BIN)
	rm -f $(DESTDIR)$(PREFIX)/share/applications/gerenciador-usuario.desktop
	rm -rf $(DESTDIR)$(PREFIX)/share/gerenciador-usuario

clean:
	rm -f $(BIN)

.PHONY: all install uninstall clean
