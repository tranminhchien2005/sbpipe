ifneq ($(KERNELRELEASE),)
obj-m := sbpipe.o
ccflags-y += -Werror
else
KDIR ?= /lib/modules/$(shell uname -r)/build
UCC ?= $(CROSS_COMPILE)gcc
UFLAGS ?= -O2 -g
WARN := -std=gnu11 -Wall -Wextra -Wpedantic -Werror
PROGRAMS := tests/test_sbpipe tests/stress

.PHONY: all module negative tests check-kdir clean run
all: module tests negative

check-kdir:
	@test -f "$(KDIR)/Makefile" || { echo "Thieu kernel build tree: $(KDIR). Xem README.md."; exit 1; }

module: check-kdir
	$(MAKE) -C "$(KDIR)" M="$(CURDIR)" modules

negative: check-kdir
	$(MAKE) -C "$(KDIR)" M="$(CURDIR)/tests/negative" modules

tests: $(PROGRAMS)

tests/%: tests/%.c
	$(UCC) $(UFLAGS) $(WARN) -pthread $< -o $@ $(ULDFLAGS)

run: all
	sudo bash ./run_tests.sh

clean:
	$(RM) $(PROGRAMS)
	@if test -f "$(KDIR)/Makefile"; then \
		$(MAKE) -C "$(KDIR)" M="$(CURDIR)/tests/negative" clean && \
		$(MAKE) -C "$(KDIR)" M="$(CURDIR)" clean; \
	fi
endif
