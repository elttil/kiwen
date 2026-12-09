# Included by each suite's Makefile after it sets NAME and SRC. EXTRA_OBJ
# lists objects built from elsewhere in the tree, with rules of their own.
TEST_ROOT := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))
REPO := $(abspath $(TEST_ROOT)/../..)
include $(REPO)/meta/make_env
SYSROOT := $(REPO)/sysroot
TEST_INSTALL_DIR := $(SYSROOT)/test

CFLAGS += -I$(SYSROOT)/usr/include -I$(TEST_ROOT) -Wall -Wextra \
	-Wno-unused-parameter -Wno-sign-compare -MMD -MP
LDFLAGS += -B$(SYSROOT)/lib/ -L$(SYSROOT)/lib/

HARNESS_OBJ ?= harness.o report.o
OBJ := $(SRC:.c=.o) $(EXTRA_OBJ) $(HARNESS_OBJ)

$(NAME): $(OBJ) $(SYSROOT)/lib/libc.a
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS) $(LIBS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

harness.o: $(TEST_ROOT)/harness.c
	$(CC) $(CFLAGS) -c $< -o $@

report.o: $(TEST_ROOT)/report.c
	$(CC) $(CFLAGS) -c $< -o $@

# The same sources against the host's libc, for suites that are plain C.
HOST_CC ?= gcc
HOST_CFLAGS ?= -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare \
	-I$(TEST_ROOT) -MMD -MP
HOST_OBJ := $(addprefix host/,$(SRC:.c=.o) harness.o report.o)

host: host/$(NAME)

host/$(NAME): $(HOST_OBJ)
	$(HOST_CC) -o $@ $(HOST_OBJ) $(HOST_CFLAGS) -lm

host/%.o: %.c
	@mkdir -p host
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@

host/harness.o: $(TEST_ROOT)/harness.c
	@mkdir -p host
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@

host/report.o: $(TEST_ROOT)/report.c
	@mkdir -p host
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@

check-host: host/$(NAME)
	./host/$(NAME)

install: $(NAME)
	mkdir -p $(TEST_INSTALL_DIR)
	cp $(NAME) $(TEST_INSTALL_DIR)/

clean:
	rm -f $(NAME) *.o *.d
	rm -rf host

.PHONY: host check-host install clean

-include $(OBJ:.o=.d) $(HOST_OBJ:.o=.d)
