CC = gcc
CFLAGS = -Wall -Wextra -std=c99 -D_GNU_SOURCE
LIBS = -lutil
TARGET = tmux
SOURCES = src/tmux.c

# Default target
all: $(TARGET)

# Build the main executable
$(TARGET): $(SOURCES)
	$(CC) $(CFLAGS) -o $(TARGET) $(SOURCES) $(LIBS)

# Clean build artifacts
clean:
	rm -f $(TARGET)
	rm -f /tmp/tmux_socket

# Install (optional)
install: $(TARGET)
	cp $(TARGET) /usr/local/bin/

# Uninstall
uninstall:
	rm -f /usr/local/bin/$(TARGET)

# Debug build
debug: CFLAGS += -g -DDEBUG
debug: $(TARGET)

# Run tests (you can add test commands here)
test: $(TARGET)
	@echo "Running basic tests..."
	@echo "Test 1: Starting server in background"
	./$(TARGET) &
	@sleep 1
	@echo "Test 2: Creating session"
	./$(TARGET) new test_session &
	@sleep 1
	@echo "Test 3: Listing sessions"
	./$(TARGET) list
	@echo "Cleaning up..."
	@pkill -f "./$(TARGET)" || true
	@rm -f /tmp/tmux_socket

.PHONY: all clean install uninstall debug test
