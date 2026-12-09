NAME := run
SRC := run.c
HARNESS_OBJ := report.o
SUITES := $(patsubst %/Makefile,%,$(wildcard */Makefile))

all: run suites

include test.mk

suites:
	for s in $(SUITES); do $(MAKE) -C $$s || exit 1; done

install: install-unit

install-unit:
	mkdir -p $(TEST_INSTALL_DIR)
	cp unit $(TEST_INSTALL_DIR)/

install-all: install
	for s in $(SUITES); do $(MAKE) -C $$s install || exit 1; done

clean-all: clean
	for s in $(SUITES); do $(MAKE) -C $$s clean; done

.PHONY: all suites install-unit install-all clean-all
