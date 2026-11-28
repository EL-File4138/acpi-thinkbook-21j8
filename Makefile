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
PKG_CONFIG ?= pkg-config
DAEMON_CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Werror $(CFLAGS) $(shell $(PKG_CONFIG) --cflags libsystemd)
DAEMON_LDFLAGS ?= $(LDFLAGS) $(shell $(PKG_CONFIG) --libs libsystemd)

.PHONY: all daemon gui gui-locales clean test test-core test-daemon test-gui test-tools test-ideapad

all:
	$(MAKE) -C integration/ideapad KDIR=$(KDIR) SOURCE=$(IDEAPAD_SOURCE) ALLOW_SOURCE_MISMATCH=$(ALLOW_SOURCE_MISMATCH)
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

daemon: daemon/thinkbook-21j8d daemon/thinkbookctl

gui-locales:
	@for lang in $$(cat gui/po/LINGUAS); do \
		mkdir -p gui/target/locale/$$lang/LC_MESSAGES; \
		msgfmt -c -o gui/target/locale/$$lang/LC_MESSAGES/thinkbook-21j8-gui.mo gui/po/$$lang.po; \
	done

gui: gui-locales
	cargo build --manifest-path gui/Cargo.toml --release

daemon/thinkbook-21j8d: daemon/thinkbook-21j8d.c daemon/controller_core.c daemon/controller_core.h
	$(HOSTCC) $(DAEMON_CFLAGS) daemon/thinkbook-21j8d.c daemon/controller_core.c -o $@ $(DAEMON_LDFLAGS)

daemon/thinkbookctl: daemon/thinkbookctl.c daemon/controller_core.c daemon/controller_core.h
	$(HOSTCC) $(DAEMON_CFLAGS) daemon/thinkbookctl.c daemon/controller_core.c -o $@ $(DAEMON_LDFLAGS)

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
	$(MAKE) -C integration/ideapad KDIR=$(KDIR) clean
	rm -f .control-test .transaction-test .supervisor-test .policy-test \
		.profile-transaction-test .power-test .power-transport-test \
		daemon/thinkbook-21j8d daemon/thinkbookctl daemon/.controller-core-test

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

test-daemon: daemon
	$(HOSTCC) $(DAEMON_CFLAGS) daemon/controller_core.c daemon/controller_core_test.c -o daemon/.controller-core-test $(DAEMON_LDFLAGS)
	./daemon/.controller-core-test
	bash daemon/test_dbus_e2e.sh

test-gui:
	cargo test --manifest-path gui/Cargo.toml

test-tools:
	python3 -B -m unittest discover -s tools -p 'test_*.py' -v

test-ideapad:
	$(MAKE) -C integration/ideapad check

test: test-core test-daemon test-tools test-ideapad
