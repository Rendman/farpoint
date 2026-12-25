# Userspace M1 tools. Build where they run (the guest has older glibc):
#   make -C tools   ->  build/tools/farpoint-kmstest, farpoint-capture, farpoint-wlclient
# farpoint-wlclient is built only when Wayland/EGL/GLES development files are present.
CXX ?= g++
CC ?= gcc
CXXFLAGS ?= -O2 -g
CXXFLAGS += -std=c++20 -Wall -Wextra -Werror
OUT ?= ../build/tools
GEN := $(OUT)/gen

HAVE_WL := $(shell pkg-config --exists wayland-client wayland-egl egl glesv2 wayland-protocols && echo y)
WL_PROTOS := $(shell pkg-config --variable=pkgdatadir wayland-protocols 2>/dev/null)
HAVE_AV := $(shell pkg-config --exists libavcodec libavutil libswscale libva libva-drm libdrm libpipewire-0.3 opus openssl && echo y)
TARGETS := $(OUT)/farpoint-kmstest $(OUT)/farpoint-capture $(if $(HAVE_WL),$(OUT)/farpoint-wlclient) \
           $(if $(HAVE_AV),$(OUT)/farpoint-host $(OUT)/farpoint-client $(OUT)/farpoint-audio-test) \
           $(if $(and $(HAVE_AV),$(shell pkg-config --exists gbm && echo y)),$(OUT)/farpoint-gpuenc-test) \
           $(if $(shell pkg-config --exists gbm egl glesv2 && echo y),$(OUT)/farpoint-readback-bench)

all: $(TARGETS)

$(OUT)/farpoint-readback-bench: readback_bench.cpp
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) $< -o $@ $(shell pkg-config --libs gbm egl glesv2)

$(OUT)/farpoint-kmstest: kmstest/farpoint_kmstest.cpp
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) $(shell pkg-config --cflags libdrm) $< -o $@ $(shell pkg-config --libs libdrm)

$(OUT)/farpoint-capture: ../host/farpoint_capture.cpp ../driver/linux/farpoint_drm_uapi.h
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) $(shell pkg-config --cflags libdrm) $< -o $@

$(GEN)/xdg-shell%: $(WL_PROTOS)/stable/xdg-shell/xdg-shell.xml
	@mkdir -p $(GEN)
	wayland-scanner $(if $(filter %.h,$@),client-header,private-code) $< $@

$(GEN)/presentation-time%: $(WL_PROTOS)/stable/presentation-time/presentation-time.xml
	@mkdir -p $(GEN)
	wayland-scanner $(if $(filter %.h,$@),client-header,private-code) $< $@

$(GEN)/pointer-constraints-unstable-v1%: $(WL_PROTOS)/unstable/pointer-constraints/pointer-constraints-unstable-v1.xml
	@mkdir -p $(GEN)
	wayland-scanner $(if $(filter %.h,$@),client-header,private-code) $< $@

$(GEN)/relative-pointer-unstable-v1%: $(WL_PROTOS)/unstable/relative-pointer/relative-pointer-unstable-v1.xml
	@mkdir -p $(GEN)
	wayland-scanner $(if $(filter %.h,$@),client-header,private-code) $< $@

WL_PROTO_NAMES := xdg-shell presentation-time pointer-constraints-unstable-v1 relative-pointer-unstable-v1
WL_GEN := $(foreach n,$(WL_PROTO_NAMES),$(GEN)/$(n)-client-protocol.h $(GEN)/$(n)-protocol.c)

$(OUT)/farpoint-wlclient: wlclient/farpoint_wlclient.cpp $(WL_GEN)
	for n in $(WL_PROTO_NAMES); do $(CC) -O2 -c $(GEN)/$$n-protocol.c -o $(GEN)/$$n-protocol.o || exit 1; done
	$(CXX) $(CXXFLAGS) -I$(GEN) $(shell pkg-config --cflags wayland-client wayland-egl egl glesv2) $< \
	  $(foreach n,$(WL_PROTO_NAMES),$(GEN)/$(n)-protocol.o) -o $@ \
	  $(shell pkg-config --libs wayland-client wayland-egl egl glesv2)

# M2: host service and Farstation client (FFmpeg + VAAPI + libdrm). Build the client in the
# guest (Debian 13, same glibc as Farstation) and copy it over.
AV_PKGS := libavcodec libavutil libswscale
$(OUT)/farpoint-host: ../host/farpoint_host.cpp ../host/gpu_encode.h ../host/audio_capture.h ../host/mic_source.h ../host/usb_attach.h ../host/cam_sink.h ../common/farpoint_cam.h ../host/cam_sink.h ../common/farpoint_cam.h ../common/farpoint_usb.h ../common/farpoint_resample.h ../common/farpoint_proto.h ../common/farpoint_tls.h ../driver/linux/farpoint_drm_uapi.h ../common/farpoint_log.h ../common/farpoint_time.h
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -pthread $(shell pkg-config --cflags $(AV_PKGS) libva libdrm libpipewire-0.3 opus openssl libzstd) $< -o $@ \
	  $(shell pkg-config --libs $(AV_PKGS) libva libpipewire-0.3 opus openssl libzstd)

$(OUT)/farpoint-audio-test: ../host/farpoint_audio_test.cpp ../host/audio_capture.h ../client/audio_out.h ../common/farpoint_proto.h
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -pthread $(shell pkg-config --cflags libpipewire-0.3 opus) $< -o $@ \
	  $(shell pkg-config --libs libpipewire-0.3 opus) -lm

$(OUT)/farpoint-client: ../client/farpoint_client.cpp ../client/panel.h ../client/audio_out.h ../client/mic_in.h ../client/usb_forward.h ../client/cam_in.h ../common/farpoint_cam.h ../client/cam_in.h ../common/farpoint_cam.h ../common/farpoint_usb.h ../common/farpoint_resample.h ../common/farpoint_proto.h ../common/farpoint_tls.h ../common/farpoint_time.h ../common/farpoint_offset.h
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) -pthread $(shell pkg-config --cflags $(AV_PKGS) libva libva-drm libdrm libpipewire-0.3 opus openssl freetype2) $< -o $@ \
	  $(shell pkg-config --libs $(AV_PKGS) libva libva-drm libdrm libpipewire-0.3 opus openssl freetype2)

# M3: GPU frame path self-test (dma-buf -> VAAPI -> h264_vaapi), no driver needed.
$(OUT)/farpoint-gpuenc-test: ../host/farpoint_gpuenc_test.cpp ../host/gpu_encode.h
	@mkdir -p $(OUT)
	$(CXX) $(CXXFLAGS) $(shell pkg-config --cflags $(AV_PKGS) libva libdrm gbm) $< -o $@ \
	  $(shell pkg-config --libs $(AV_PKGS) libva gbm)

clean:
	rm -rf $(OUT)/farpoint-kmstest $(OUT)/farpoint-capture $(OUT)/farpoint-wlclient $(OUT)/farpoint-host \
	  $(OUT)/farpoint-client $(OUT)/farpoint-gpuenc-test $(GEN)

.PHONY: all clean
