obj-m += uid_speed.o
KDIR ?= /opt/ddk/kdir/android12-5.10

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- LLVM=1 LLVM_IAS=1 modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
