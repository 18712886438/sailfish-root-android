CC ?= gcc
CFLAGS := -O3 -std=gnu11 -Wall -Wextra -Wno-unused-parameter -I. -Ianland
LDFLAGS := -lwayland-server -ldl -lpthread -lm

SRCS := sfos_anland_bridge.c anland/display_producer.c anland/socket_utils.c
TARGET := sfos-anland-bridge

all: $(TARGET)

$(TARGET): $(SRCS)
	$(CC) $(CFLAGS) -o $@ $(SRCS) $(LDFLAGS)

clean:
	rm -f $(TARGET)
