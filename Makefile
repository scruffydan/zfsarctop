# SPDX-License-Identifier: BSD-2-Clause
PREFIX ?= /usr/local
DESTDIR ?=
CARGO ?= cargo
RELEASE_DIR ?= target/release
BINDIR = $(DESTDIR)$(PREFIX)/bin
MAN1DIR = $(DESTDIR)$(PREFIX)/share/man/man1

.PHONY: all test test-tty install uninstall clean

all: zatop

zatop: Cargo.toml Cargo.lock src/main.rs src/probe.rs src/stats.rs src/terminal.rs src/view.rs
	$(CARGO) build --release --locked
	cp "$(RELEASE_DIR)/zatop" zatop

test:
	$(CARGO) test --locked --bin zatop

test-tty: zatop
	$(CARGO) test --locked --test tty -- --ignored

install: zatop
	install -d "$(BINDIR)" "$(MAN1DIR)"
	install -m 0555 zatop "$(BINDIR)/zatop"
	install -m 0444 zatop.1 "$(MAN1DIR)/zatop.1"

uninstall:
	rm -f "$(BINDIR)/zatop" "$(MAN1DIR)/zatop.1"

clean:
	$(CARGO) clean
	rm -f zatop
