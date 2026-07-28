ifeq ($(VALIDATION),1)
obj-m += thinkbook_validation.o
else
obj-m += thinkbook_wmi_fan.o
endif

KDIR ?= /lib/modules/$(shell uname -r)/build

.PHONY: all clean

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
