CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra -std=c11
all: client-tui server-tui
client-tui: client_tui.c panels.h theme.h ../common/process_identity.h ../common/monitor.h ../protocol.h
	$(CC) $(CFLAGS) -D_XOPEN_SOURCE_EXTENDED -o $@ $< -lncursesw
server-tui: server_tui.c panels.h theme.h ../common/monitor_format.h ../protocol.h
	$(CC) $(CFLAGS) -D_XOPEN_SOURCE_EXTENDED -o $@ $< -lncursesw
clean:
	rm -f client-tui server-tui
.PHONY: all clean
