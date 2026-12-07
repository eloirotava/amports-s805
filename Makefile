# amvdecw: decodificador de video da Amlogic (amports do kernel 3.10 do
# LibreELEC, intocado) para Meson8b/S805 em kernel atual.
#   make KDIR=/arvore/do/kernel ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf-
KDIR ?= /lib/modules/$(shell uname -r)/build
ARCH ?= arm
CROSS_COMPILE ?= arm-linux-gnueabihf-
BUILD := $(CURDIR)/build

all: modules

$(BUILD)/.stamp: $(shell find vendor compat patches dt -type f 2>/dev/null) Kbuild
	rm -rf ./build
	cp -a vendor ./build
	cp -a compat ./build/compat
	cp Kbuild ./build/Kbuild
	set -e; for p in $$(ls patches/*.patch 2>/dev/null | sort); do \
		echo "patch $$p"; patch -s -p1 -d ./build < $$p; done
	dtc -q -I dts -O dtb -o ./build/compat/amvdecw-s805.dtbo dt/amvdecw-s805.dtso
	touch $@

modules: $(BUILD)/.stamp
	$(MAKE) -C $(KDIR) M=$(BUILD) ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) modules

clean:
	rm -rf ./build

.PHONY: all modules clean
