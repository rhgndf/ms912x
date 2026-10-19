ms91xx-y := \
	ms91xx_registers.o \
	ms91xx_connector.o \
	ms91xx_transfer.o \
	ms91xx_drv.o

obj-m := ms91xx.o

KVER ?= $(shell uname -r)
KSRC ?= /lib/modules/$(KVER)/build

all:	modules

modules:
	make CHECK="/usr/bin/sparse" -C $(KSRC) M=$(PWD) modules

clean:
	make -C $(KSRC) M=$(PWD) clean
	rm -f $(PWD)/Module.symvers $(PWD)/*.ur-safe
