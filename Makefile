CC ?= cc
CFLAGS ?= -O2
PREFIX ?= $(HOME)/.local
BIN ?= abush

OS := $(shell uname -s)
ifeq ($(OS),Darwin)
CPPFLAGS += -D_DARWIN_C_SOURCE
else ifeq ($(OS),FreeBSD)
LDLIBS += -lutil
else
CPPFLAGS += -D_DEFAULT_SOURCE
LDLIBS += -lutil
endif

ifneq ($(RUNTIME_ROOT),)
runtime_flag = '-DABUSH_RUNTIME_ROOT="$(RUNTIME_ROOT)"'
endif

all: $(BIN)

$(BIN): abush.c terminal.c terminal.h
	$(CC) $(CPPFLAGS) $(runtime_flag) $(CFLAGS) -std=c11 -Wall -Wextra -Wpedantic $(LDFLAGS) -o $@ abush.c terminal.c $(LDLIBS)

install: abush
	install -d "$(DESTDIR)$(PREFIX)/bin"
	install -m 755 abush "$(DESTDIR)$(PREFIX)/bin/abush"

test: abush
	python3 tests/integration.py

clean:
	rm -f abush

.PHONY: all install test clean
