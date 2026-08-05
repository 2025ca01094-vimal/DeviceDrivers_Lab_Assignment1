# SPDX-License-Identifier: GPL-2.0
obj-m += bitsmon.o

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

install: all
	sudo insmod bitsmon.ko

uninstall:
	sudo rmmod bitsmon

checkpatch:
	$(KDIR)/scripts/checkpatch.pl --file --no-tree bitsmon.c

.PHONY: all clean install uninstall checkpatch
