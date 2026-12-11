CC       ?= cc
CPPFLAGS ?= -D_GNU_SOURCE
CFLAGS   ?= -std=c11 -O2 -g -Wall -Wextra -Wpedantic
LDLIBS   ?= $(shell pkg-config --libs libarchive 2>/dev/null || echo -larchive)
CFLAGS   += $(shell pkg-config --cflags libarchive 2>/dev/null)

SRCS = main.c util.c detect.c ingest.c commands.c
OBJS = $(SRCS:.c=.o)

.PHONY: all clean test

all: bolt

bolt: $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS) $(LDFLAGS) $(LDLIBS)

%.o: %.c bolt.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

test: bolt
	./test.sh

clean:
	rm -f bolt $(OBJS)
