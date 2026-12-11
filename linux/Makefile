CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -pthread

TARGETS = linux_bt_server linux_bt_client linux_bt_uart

all: $(TARGETS)

%: %.c
	$(CC) $(CFLAGS) $< -o $@

clean:
	rm -f $(TARGETS)
