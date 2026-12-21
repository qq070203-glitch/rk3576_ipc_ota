CC      ?= gcc
CFLAGS  ?= -std=c11 -O2 -Wall -Wextra -Werror -Iinclude
LDFLAGS ?= -pthread -lrt

BUILD_DIR := build
SO_LIB    := $(BUILD_DIR)/libipc_bus.so
LIB_OBJS  := $(BUILD_DIR)/shm_bus.o $(BUILD_DIR)/sha256.o \
             $(BUILD_DIR)/ota_manager.o $(BUILD_DIR)/blackbox.o

.PHONY: all clean test test-asan test-tsan

all: $(SO_LIB) $(BUILD_DIR)/edge_daemon $(BUILD_DIR)/edge_ctl \
     $(BUILD_DIR)/ota_cli $(BUILD_DIR)/fault_worker $(BUILD_DIR)/test_ipc_ota

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(SO_LIB): src/shm_bus.c include/shm_bus.h include/ipc_schema.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -fPIC -shared src/shm_bus.c -o $@ $(LDFLAGS)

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

$(BUILD_DIR)/test_ipc_ota: $(LIB_OBJS) $(BUILD_DIR)/test_ipc_ota.o
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

test: all
	./$(BUILD_DIR)/test_ipc_ota

test-asan: | $(BUILD_DIR)
	$(CC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -Iinclude \
		src/shm_bus.c src/sha256.c src/ota_manager.c src/blackbox.c src/test_ipc_ota.c \
		-o $(BUILD_DIR)/test_ipc_ota_asan -pthread -lrt
	./$(BUILD_DIR)/test_ipc_ota_asan

test-tsan: | $(BUILD_DIR)
	$(CC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=thread -fno-omit-frame-pointer -Iinclude \
		src/shm_bus.c src/sha256.c src/ota_manager.c src/blackbox.c src/test_ipc_ota.c \
		-o $(BUILD_DIR)/test_ipc_ota_tsan -pthread -lrt
	setarch $$(uname -m) -R ./$(BUILD_DIR)/test_ipc_ota_tsan

clean:
	rm -rf $(BUILD_DIR)
