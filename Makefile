CC ?= cc
CFLAGS ?= -std=c11 -Wall -Wextra -Werror -O2
BIN := procview

all: $(BIN)

$(BIN): main.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f $(BIN)

.PHONY: all clean
