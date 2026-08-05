# SPDX-License-Identifier: GPL-2.0
obj-m += bitsmem.o

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)
CHECKPATCH := $(KDIR)/scripts/checkpatch.pl

all: kdir-check
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
	rm -rf evidence

install: all
	sudo insmod bitsmem.ko

uninstall:
	sudo rmmod bitsmem

checkpatch: kdir-check
	@if [ -x "$(CHECKPATCH)" ]; then \
		$(CHECKPATCH) --file --no-tree bitsmem.c; \
	else \
		echo "checkpatch.pl not found under $(KDIR)/scripts/"; \
		echo "  Ubuntu:        sudo apt install linux-headers-$$(uname -r)"; \
		echo "  Raspberry Pi:  clone github.com/raspberrypi/linux and pass"; \
		echo "                 CHECKPATCH=/path/to/linux/scripts/checkpatch.pl"; \
		exit 1; \
	fi

kdir-check:
	@test -d "$(KDIR)" || { \
		echo "KDIR '$(KDIR)' not found - matching kernel headers are not installed."; \
		echo "  Ubuntu:        sudo apt install linux-headers-$$(uname -r)"; \
		echo "  Raspberry Pi:  sudo apt install raspberrypi-kernel-headers"; \
		exit 1; \
	}

test: all
	./test.sh

.PHONY: all clean install uninstall checkpatch kdir-check test
