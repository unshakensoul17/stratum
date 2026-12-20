obj-m += hybmem_comp.o hybmem_hybrid.o hybmem_lzav.o hybmem_kbench.o hybmem_blk.o
ccflags-y += -I$(src)/kshims
KDIR  ?= /lib/modules/$(shell uname -r)/build
PWD   := $(shell pwd)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
