CC      ?= cc
PKG_CFG ?= pkg-config

ARCHIVE_CFLAGS := $(shell $(PKG_CFG) --cflags libarchive 2>/dev/null)
ARCHIVE_LIBS   := $(shell $(PKG_CFG) --libs libarchive 2>/dev/null || echo -larchive)

CFLAGS     ?= -O2 -g
ALL_CFLAGS := -std=c17 -D_GNU_SOURCE -Wall -Wextra -Wpedantic $(ARCHIVE_CFLAGS) $(CFLAGS)
LDFLAGS    ?=
LDLIBS     := $(ARCHIVE_LIBS)

SRCS := main.c util.c detect.c ingest.c commands.c
OBJS := $(SRCS:.c=.o)

.PHONY: all clean test release

all: bolt

bolt: $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)

%.o: %.c bolt.h
	$(CC) $(ALL_CFLAGS) -c -o $@ $<

test: bolt
	./test.sh

release:
	./build-release.sh

clean:
	rm -f bolt $(OBJS)
