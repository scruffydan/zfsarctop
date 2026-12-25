# SPDX-License-Identifier: BSD-2-Clause
PREFIX ?= /usr/local
DESTDIR ?=
GO ?= go
BINDIR = $(DESTDIR)$(PREFIX)/bin
MAN1DIR = $(DESTDIR)$(PREFIX)/share/man/man1

.PHONY: all test install uninstall clean

all: zatop

zatop: go.mod main.go stats.go view.go
	$(GO) build -trimpath -buildvcs=false -o zatop .

test:
	$(GO) test ./...
	$(GO) vet ./...

install: zatop
	install -d "$(BINDIR)" "$(MAN1DIR)"
	install -m 0555 zatop "$(BINDIR)/zatop"
	install -m 0444 zatop.1 "$(MAN1DIR)/zatop.1"

uninstall:
	rm -f "$(BINDIR)/zatop" "$(MAN1DIR)/zatop.1"

clean:
	rm -f zatop
