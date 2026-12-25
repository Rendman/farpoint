# phase-replay: the Windows host's phase lock, replayed offline over recorded session logs (see phase_replay.cpp).
# PHASE_LOCK: the phase_lock.h to replay (default: the host's own).
ROOT := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/../..)
PHASE_LOCK ?= $(ROOT)/host/win/phase_lock.h
OUT ?= $(ROOT)/build/phase-replay
CXXFLAGS ?= -O2 -g -Wall -Wextra

$(OUT)/phase-replay: phase_replay.cpp $(PHASE_LOCK)
	@mkdir -p $(OUT)
	$(CXX) -std=c++20 $(CXXFLAGS) '-DPHASE_LOCK_H="$(PHASE_LOCK)"' -o $@ phase_replay.cpp

.PHONY: clean
clean:
	rm -f $(OUT)/phase-replay
