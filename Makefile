CC      ?= gcc
CFLAGS  ?= -std=c11 -O2 -Wall -Wextra -Werror -Iinclude
LDFLAGS ?= -pthread -lrt

BUILD_DIR := build
LIB_OBJS  := $(BUILD_DIR)/shm_bus.o $(BUILD_DIR)/sha256.o \
             $(BUILD_DIR)/ota_manager.o $(BUILD_DIR)/blackbox.o

.PHONY: all clean

all: $(BUILD_DIR)/edge_daemon $(BUILD_DIR)/edge_ctl \
     $(BUILD_DIR)/ota_cli $(BUILD_DIR)/fault_worker

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/%.o: src/%.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR)/edge_daemon: $(LIB_OBJS) $(BUILD_DIR)/edge_daemon.o
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD_DIR)/edge_ctl: $(LIB_OBJS) $(BUILD_DIR)/edge_ctl.o
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD_DIR)/ota_cli: $(LIB_OBJS) $(BUILD_DIR)/ota_cli.o
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD_DIR)/fault_worker: $(LIB_OBJS) $(BUILD_DIR)/fault_worker.o
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

clean:
	rm -rf $(BUILD_DIR)
