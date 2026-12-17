# External module build against msm8916-mainline/linux 6.12.49
# Usage (in GitHub Actions):
#   make -C <kernel-src> M=$(pwd) ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- modules

obj-m += smd_diag.o

KDIR ?= /lib/modules/$(shell uname -r)/build

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) ARCH=arm64 CROSS_COMPILE=$(CROSS_COMPILE) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) ARCH=arm64 CROSS_COMPILE=$(CROSS_COMPILE) clean
