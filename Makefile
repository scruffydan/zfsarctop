# SPDX-License-Identifier: BSD-2-Clause
PREFIX ?= /usr/local
DESTDIR ?=
GO ?= go
BINDIR = $(DESTDIR)$(PREFIX)/bin
MAN1DIR = $(DESTDIR)$(PREFIX)/share/man/man1

.PHONY: all test install uninstall clean

all: zfstop

zfstop: go.mod main.go stats.go view.go
	$(GO) build -trimpath -buildvcs=false -o zfstop .

test:
	$(GO) test ./...
	$(GO) vet ./...

install: zfstop
	install -d "$(BINDIR)" "$(MAN1DIR)"
	install -m 0555 zfstop "$(BINDIR)/zfstop"
	install -m 0444 zfstop.1 "$(MAN1DIR)/zfstop.1"

uninstall:
	rm -f "$(BINDIR)/zfstop" "$(MAN1DIR)/zfstop.1"

clean:
	rm -f zfstop
