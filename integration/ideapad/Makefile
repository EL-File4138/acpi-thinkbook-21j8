# Build only the patched distribution driver; never install or load implicitly.
obj-m += ideapad-laptop.o
ccflags-y += -I$(src) $(if $(wildcard $(src)/ideapad-compat.h),-include $(src)/ideapad-compat.h)

KDIR ?= /lib/modules/$(shell uname -r)/build
KERNEL_SRC ?= $(KDIR)
SOURCE ?= $(KERNEL_SRC)/drivers/platform/x86/lenovo
ALLOW_SOURCE_MISMATCH ?= 0

.PHONY: all prepare check clean

all: prepare
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules
	test "$$(awk '$$2 == "ideapad_tb21j8_transaction" {print $$2}' Module.symvers)" = ideapad_tb21j8_transaction
	@for symbol in ideapad_tb21j8_profile_bind ideapad_tb21j8_profile_unbind; do \
		test "$$(awk -v symbol=$$symbol '$$2 == symbol {print $$2}' Module.symvers)" = $$symbol || exit 1; \
	done

check:
	python3 -B test_delegation_structural.py

prepare:
	@set -eu; \
	kver="$$(sed 's/-.*//' "$(KDIR)/include/config/kernel.release" 2>/dev/null || true)"; \
	if [ ! -f "$(SOURCE)/ideapad-laptop.c" ] || [ ! -f "$(SOURCE)/ideapad-laptop.h" ]; then \
		echo "Missing ideapad-laptop.{c,h} in $(SOURCE) (KDIR kernel $${kver:-unknown}). Pass KERNEL_SRC=/path/to/linux-$${kver:-X.Y.Z} or SOURCE=/path/to/dir." >&2; \
		exit 1; \
	fi; \
	sver="$(SOURCE_VERSION)"; \
	if [ -z "$$sver" ]; then \
		dir="$$(cd "$(SOURCE)" && pwd)"; \
		for _ in 1 2 3 4 5 6; do \
			if [ -f "$$dir/.kernel-version" ]; then \
				sver="$$(sed 's/-.*//' "$$dir/.kernel-version" | head -n1)"; \
				break; \
			fi; \
			if [ -f "$$dir/Makefile" ] && grep -q '^VERSION = ' "$$dir/Makefile" && grep -q '^PATCHLEVEL = ' "$$dir/Makefile"; then \
				v="$$(awk -F' = ' '/^VERSION = /{print $$2; exit}' "$$dir/Makefile")"; \
				p="$$(awk -F' = ' '/^PATCHLEVEL = /{print $$2; exit}' "$$dir/Makefile")"; \
				s="$$(awk -F' = ' '/^SUBLEVEL = /{print $$2; exit}' "$$dir/Makefile")"; \
				sver="$${v}.$${p}.$${s}"; \
				break; \
			fi; \
			[ "$$dir" = "/" ] && break; \
			dir="$$(dirname "$$dir")"; \
		done; \
	fi; \
	if [ "$(ALLOW_SOURCE_MISMATCH)" != "1" ] && [ -n "$$kver" ]; then \
		if [ -z "$$sver" ]; then \
			echo "Cannot verify kernel version of $(SOURCE) against KDIR ($$kver). Add .kernel-version or set SOURCE_VERSION=$$kver." >&2; \
			exit 1; \
		fi; \
		if [ "$$sver" != "$$kver" ]; then \
			echo "Kernel version mismatch: SOURCE is $$sver but KDIR is $$kver. Pass matching KERNEL_SRC/SOURCE or ALLOW_SOURCE_MISMATCH=1." >&2; \
			exit 1; \
		fi; \
	fi
	cp "$(SOURCE)/ideapad-laptop.c" ideapad-laptop.c
	cp "$(SOURCE)/ideapad-laptop.h" ideapad-laptop.h
	if [ -f "$(SOURCE)/ideapad-compat.h" ]; then \
		cp "$(SOURCE)/ideapad-compat.h" ideapad-compat.h; \
	else \
		rm -f ideapad-compat.h; \
	fi
	patch --batch --forward --fuzz=0 -p0 < bridge.patch
	patch --batch --forward --fuzz=0 -p0 < delegation.patch

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
	rm -f ideapad-laptop.c ideapad-laptop.h ideapad-compat.h *.orig *.rej Module.symvers
