obj-m += panel-raspberrypi-touchscreen.o

# Package version, passed by dkms.conf; shown by "modinfo -F version".
ifneq ($(FYSETC_VERSION),)
ccflags-y += -DFYSETC_VERSION='"$(FYSETC_VERSION)"'
endif

KERNELRELEASE ?= $(shell uname -r)
KDIR ?= /lib/modules/$(KERNELRELEASE)/build

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules
clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
