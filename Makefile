# SPDX-License-Identifier: BSD-2-Clause
PREFIX ?= /usr/local
DESTDIR ?=
CC ?= cc
CFLAGS ?= -Os
WARN = -Wall -Wextra -Wpedantic -std=gnu11
BINDIR = $(DESTDIR)$(PREFIX)/bin
MAN1DIR = $(DESTDIR)$(PREFIX)/share/man/man1
COMMON = stats.c smart.c view.c
SOURCES = main.c command.c $(COMMON)

.PHONY: all test test-tty install uninstall clean

all: zatop

zatop: $(SOURCES) zatop.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) -o $@ $(SOURCES) -lm

zatop.test: tests.c $(COMMON) zatop.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) -o $@ tests.c $(COMMON) -lm

command.test: command_test.c command.c zatop.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) -o $@ command_test.c command.c

test: zatop.test command.test
	./zatop.test
	./command.test

tty.test: tty_test.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARN) $(LDFLAGS) -o $@ tty_test.c -lutil

test-tty: zatop tty.test
	./tty.test

install: zatop
	install -d "$(BINDIR)" "$(MAN1DIR)"
	install -m 0555 zatop "$(BINDIR)/zatop"
	install -m 0444 zatop.1 "$(MAN1DIR)/zatop.1"

uninstall:
	rm -f "$(BINDIR)/zatop" "$(MAN1DIR)/zatop.1"

clean:
	rm -f zatop zatop.test command.test tty.test
