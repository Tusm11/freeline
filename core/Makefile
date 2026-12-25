# Makefile for freeline library
CC?= cc #if you want to use a different compiler, set the CC variable when invoking make
CFLAGS ?= -O2 -Wall -Wextra -Wpedantic -Wshadow -std=c11 -fPIC # compilation flags
LDFLAGS?= # linking flags

SRC := freeline.c
OBJ := $(SRC:.c=.o)
LIB:= libfreeline.so
TEST:= smoke_test

all: $(LIB) $(TEST)

$(LIB):$(OBJ)
	$(CC) -shared -o $@ $^ $(LDFLAGS)

$(TEST): smoke_test.c $(OBJ)
	$(CC) $(CFLAGS) -o $@ smoke_test.c $(OBJ)

%.o: %.c freeline.h
	$(CC) $(CFLAGS) -c -o $@ $<

test: $(TEST)
	./$(TEST)

clean:
	rm -f $(OBJ) $(LIB) $(TEST) /tmp/freeline.state

.PHONY: all test clean
