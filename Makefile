KDIR ?= /lib/modules/$(shell uname -r)/build

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR)/hda/codecs/realtek modules
	$(MAKE) -C $(KDIR) M=$(CURDIR)/gb4-max98390 modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR)/hda/codecs/realtek clean
	$(MAKE) -C $(KDIR) M=$(CURDIR)/gb4-max98390 clean
