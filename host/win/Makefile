# farpoint-host for Windows. Build in MSYS2's UCRT64 shell (packages: tools/winguest/winguest.py provision):
#   make -C host/win            -> build/win/farpoint-host.exe
#   make -C host/win dist       -> build/win/dist: the exe and the DLLs it needs from MSYS2 (copy anywhere)
CXX ?= g++
OUT ?= ../../build/win
CXXFLAGS ?= -O2 -g
CXXFLAGS += -std=c++20 -Wall -Wextra -Werror -D__USE_MINGW_ANSI_STDIO=1 -D_WIN32_WINNT=0x0A00
PKGS := libavcodec libavutil libswscale opus openssl libzstd
LIBS := $(shell pkg-config --libs $(PKGS)) -ld3d11 -ldxgi -ldwmapi -lshell32 -lgdi32 -lole32 -lws2_32 -liphlpapi -luuid -lksuser -lsetupapi -lnewdev -lcfgmgr32 -lwinmm -lavrt -lcrypt32 -lmfplat -lmf -lmfreadwrite -lmfuuid -static-libgcc -static-libstdc++

$(OUT)/farpoint-host.exe: farpoint_host_win.cpp idd_client.h phase_lock.h service.h ../../driver/windows/farpoint_idd_uapi.h ../../common/farpoint_platform.h ../../common/farpoint_proto.h ../../common/farpoint_tls.h ../../common/farpoint_log.h ../../common/farpoint_time.h
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) $(shell pkg-config --cflags $(PKGS)) $< -o $@ $(LIBS)

dist: $(OUT)/farpoint-host.exe
	@rm -rf $(OUT)/dist && mkdir -p $(OUT)/dist
	cp $< $(OUT)/dist/
	ldd $< | awk '$$3 ~ /^\/ucrt64\// {print $$3}' | sort -u | xargs -r -I{} cp {} $(OUT)/dist/

.PHONY: dist
