CC       = gcc
CFLAGS   = -std=c11 -Wall -Wextra -Wpedantic -O2 -g -Iinclude -D_POSIX_C_SOURCE=200809L
LDFLAGS  =

SRC_DIR   = src
BUILD_DIR = build
TEST_DIR  = tests

TARGET          = $(BUILD_DIR)/fire
CLIENT_TARGET   = $(BUILD_DIR)/fire-client
MONITOR_TARGET  = $(BUILD_DIR)/fire-monitor
CONTROL_TARGET  = $(BUILD_DIR)/fire-control
NET_TEST_TARGET = $(BUILD_DIR)/net-integration-test
CAPACITY_TARGET = $(BUILD_DIR)/net-capacity-test

SERVER_SRCS = $(filter-out \
	$(SRC_DIR)/client.c \
	$(SRC_DIR)/monitor.c \
	$(SRC_DIR)/control.c, \
	$(wildcard $(SRC_DIR)/*.c))

SERVER_OBJS = $(patsubst $(SRC_DIR)/%.c,$(BUILD_DIR)/%.o,$(SERVER_SRCS))

all: $(TARGET) $(CLIENT_TARGET) $(MONITOR_TARGET) $(CONTROL_TARGET)

$(TARGET): $(SERVER_OBJS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

$(CLIENT_TARGET): $(SRC_DIR)/client.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<

$(MONITOR_TARGET): $(SRC_DIR)/monitor.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<

$(CONTROL_TARGET): $(SRC_DIR)/control.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<

$(NET_TEST_TARGET): $(TEST_DIR)/net_integration.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<

$(CAPACITY_TARGET): $(TEST_DIR)/net_capacity.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<

$(BUILD_DIR)/%.o: $(SRC_DIR)/%.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

clean:
	rm -rf $(BUILD_DIR)

run: $(TARGET)
	./$(TARGET)

client: $(CLIENT_TARGET)

monitor: $(MONITOR_TARGET)

control: $(CONTROL_TARGET)

test-network: $(TARGET) $(NET_TEST_TARGET)
	bash $(TEST_DIR)/run_network_tests.sh

test-capacity: $(TARGET) $(CAPACITY_TARGET)
	bash $(TEST_DIR)/run_capacity_test.sh

-include $(SERVER_OBJS:.o=.d)

.PHONY: all clean run client monitor control test-network test-capacity