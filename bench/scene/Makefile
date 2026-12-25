# Builds the bench scene. Needs a C++20 compiler, SDL2 and OpenGL dev headers.
#   Arch/CachyOS: sdl2-compat (or sdl2), mesa, libglvnd
#   Debian 13:    libsdl2-dev libgl-dev
CXX ?= g++
BUILD ?= ../../build/bench
CXXFLAGS ?= -O2 -g
CXXFLAGS += -std=c++20 -Wall -Wextra -Werror $(shell pkg-config --cflags sdl2)
LDLIBS += $(shell pkg-config --libs sdl2) -lGL

$(BUILD)/farpoint-scene: farpoint_scene.cpp Makefile
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) $< -o $@ $(LDLIBS)

clean:
	rm -f $(BUILD)/farpoint-scene

.PHONY: clean
