# Out-of-tree build of farpoint-drm against a kernel build tree.
#   make            -> farpoint_drm.ko for the running kernel
#   make KREL=x.y   -> for another installed kernel
obj-m := farpoint_drm.o

KREL ?= $(shell uname -r)
KDIR ?= /usr/lib/modules/$(KREL)/build
BUILD ?= $(CURDIR)/../../build/driver
# Build with the same toolchain as the kernel (CachyOS kernels use clang/LTO).
LLVM_FLAG := $(if $(shell grep -s '^CONFIG_CC_IS_CLANG=y' $(KDIR)/.config),LLVM=1)

all:
	@mkdir -p $(BUILD)
	@cp -u farpoint_drm.c farpoint_drm_uapi.h $(BUILD)/
	@cp -u Kbuild $(BUILD)/Kbuild
	$(MAKE) -C $(KDIR) M=$(BUILD) $(LLVM_FLAG) modules

clean:
	rm -rf $(BUILD)

.PHONY: all clean
