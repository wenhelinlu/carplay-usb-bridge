obj-m += carplay_gadget.o

KDIR ?= $(KERNEL_SRC)
ifeq ($(KDIR),)
  KDIR := /lib/modules/$(shell uname -r)/build
endif
LLVM ?= 1
ARCH ?= arm64

all:
	$(MAKE) -C $(KDIR) M=$(PWD) ARCH=$(ARCH) LLVM=$(LLVM) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) ARCH=$(ARCH) LLVM=$(LLVM) clean
