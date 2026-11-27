obj-m += thinkbook_21j8.o
thinkbook_21j8-y := \
	production/module.o \
	production/control.o \
	production/transaction.o \
	production/supervisor.o \
	production/policy.o \
	production/policy_kernel.o \
	production/profile_transaction.o \
	production/power.o \
	production/power_transport.o

KBUILD_EXTRA_SYMBOLS += $(src)/integration/ideapad/Module.symvers

KDIR ?= /lib/modules/$(shell uname -r)/build
ifdef KERNEL_SRC
IDEAPAD_SOURCE ?= $(KERNEL_SRC)/drivers/platform/x86/lenovo
else
IDEAPAD_SOURCE ?= $(CURDIR)/packaging/ideapad-upstream
endif
ALLOW_SOURCE_MISMATCH ?= 0
HOSTCC ?= cc

.PHONY: all clean test test-core test-tools test-ideapad

all:
	$(MAKE) -C integration/ideapad KDIR=$(KDIR) SOURCE=$(IDEAPAD_SOURCE) ALLOW_SOURCE_MISMATCH=$(ALLOW_SOURCE_MISMATCH)
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
	$(MAKE) -C integration/ideapad KDIR=$(KDIR) clean
	rm -f .control-test .transaction-test .supervisor-test .policy-test \
		.profile-transaction-test .power-test .power-transport-test

test-core:
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -pedantic production/control.c production/control_test.c -o .control-test
	./.control-test
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -pedantic production/control.c production/transaction.c production/transaction_test.c -o .transaction-test
	./.transaction-test
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -pedantic production/control.c production/supervisor.c production/supervisor_test.c -o .supervisor-test
	./.supervisor-test
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -pedantic production/policy.c production/policy_test.c -o .policy-test
	./.policy-test
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -pedantic production/policy.c production/profile_transaction.c production/profile_transaction_test.c -o .profile-transaction-test
	./.profile-transaction-test
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -pedantic production/policy.c production/power.c production/power_test.c -o .power-test
	./.power-test
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -pedantic production/power_transport.c production/power_transport_test.c -o .power-transport-test
	./.power-transport-test

test-tools:
	python3 -B -m unittest discover -s tools -p 'test_*.py' -v

test-ideapad:
	$(MAKE) -C integration/ideapad check

test: test-core test-tools test-ideapad
