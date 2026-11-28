CXX ?= g++
CXXFLAGS ?= -O2 -g
CXXFLAGS += -std=c++20 -Wall -Wextra -Wpedantic -Werror -pthread -Isrc
# Static binaries: built here (Ubuntu), also run in SteamBox (CachyOS).
LDFLAGS += -static -pthread

# Library (src/usbip): copied verbatim into other projects, no tool code.
LIB_SRC := src/usbip/dualsense_device.cpp src/usbip/usbip_session.cpp src/usbip/vhci.cpp src/usbip/haptics_rtp.cpp
LIB_OBJ := $(LIB_SRC:%.cpp=build/%.o)
HDRS := $(wildcard src/usbip/*.hpp) $(wildcard src/tools/*.hpp)

# Command-line tools (src/tools): never copied.
BIN_PROTO := build/ds5-usbip-proto
BIN_ATTACH := build/ds5-usbip-attach
BIN_LOCAL := build/ds5-usbip-local
TEST_BIN := build/session_test

all: $(BIN_PROTO) $(BIN_ATTACH) $(BIN_LOCAL)

$(BIN_PROTO): build/src/tools/main.o build/src/tools/usbip_server.o $(LIB_OBJ)
	$(CXX) $^ -o $@ $(LDFLAGS)

# Outil d'attache pour l'hôte (remplace « usbip attach » s'il est absent).
$(BIN_ATTACH): build/src/tools/attach_main.o $(LIB_OBJ)
	$(CXX) $^ -o $@ $(LDFLAGS)

$(BIN_LOCAL): build/src/tools/local_main.o $(LIB_OBJ)
	$(CXX) $^ -o $@ $(LDFLAGS)

$(TEST_BIN): build/tests/cpp/session_test.o $(LIB_OBJ)
	$(CXX) $^ -o $@ $(LDFLAGS)

build/%.o: %.cpp $(HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

# Unit tests of the library (socketpair, no framework).
test: $(TEST_BIN)
	./$(TEST_BIN)

# The library must also build as C++23.
check-cxx23:
	@mkdir -p build/c++23
	@for f in $(LIB_SRC); do \
	  echo "c++23: $$f"; \
	  $(CXX) -std=c++23 -O0 -Wall -Wextra -Wpedantic -Werror -pthread -Isrc \
	    -c $$f -o build/c++23/$$(echo $$f | tr / _).o || exit 1; \
	done

# Linux client (PC Moonlight). Prebuilt in client/Dockerfile (Debian 11):
# PipeWire, ALSA and D-Bus are headers only, loaded with dlopen at run time.
CLIENT_CXXFLAGS := $(CXXFLAGS) -Iclient $(shell pkg-config --cflags libpipewire-0.3 dbus-1 2>/dev/null) -Wno-pedantic -Wno-missing-field-initializers
CLIENT_LDFLAGS := -static-libstdc++ -static-libgcc -pthread -ldl
CLIENT_CORE := client/rtp.cpp client/jitter_buffer.cpp client/settings.cpp client/mixer.cpp
CLIENT_LINUX := client/device_finder.cpp client/output_pipewire.cpp client/output_alsa.cpp \
  client/tray.cpp client/install.cpp
CLIENT_OBJ := $(patsubst %.cpp,build/%.o,$(CLIENT_CORE) $(CLIENT_LINUX))
CLIENT_HDRS := $(wildcard client/*.hpp)
BIN_CLIENT := build/ds5-usbip-client
CLIENT_TEST := build/client_test

client: $(BIN_CLIENT)

$(BIN_CLIENT): build/client/main.o $(CLIENT_OBJ)
	$(CXX) $^ -o $@ $(CLIENT_LDFLAGS)

CLIENT_TEST_OBJ := build/tests/cpp/client_test.o build/tests/cpp/client_test_core.o build/tests/cpp/client_test_linux.o build/tests/cpp/client_test_install.o

$(CLIENT_TEST): $(CLIENT_TEST_OBJ) $(CLIENT_OBJ)
	$(CXX) $^ -o $@ $(CLIENT_LDFLAGS)

build/client/%.o: client/%.cpp $(CLIENT_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CLIENT_CXXFLAGS) -c $< -o $@

build/tests/cpp/client_test%.o: tests/cpp/client_test%.cpp tests/cpp/client_check.hpp $(CLIENT_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CLIENT_CXXFLAGS) -c $< -o $@

test-client: $(CLIENT_TEST)
	./$(CLIENT_TEST)

# Portable part only (rtp, jitter buffer, settings): no Linux object needed.
build/client_test_core: tests/cpp/client_test.cpp build/tests/cpp/client_test_core.o $(patsubst %.cpp,build/%.o,$(CLIENT_CORE))
	$(CXX) $(CLIENT_CXXFLAGS) -DCLIENT_TEST_CORE_ONLY $^ -o $@ $(CLIENT_LDFLAGS)

test-client-core: build/client_test_core
	./build/client_test_core

clean:
	rm -rf build

.PHONY: all test check-cxx23 clean client test-client test-client-core
