NAME := libc
SRC := string.c stdio.c stdlib.c malloc.c misc.c guard.c more.c
include ../test.mk
# The tests must reach libc's functions, not GCC's folding or open-coding of them.
NO_FOLD := -fno-builtin -fno-tree-loop-distribute-patterns
$(SRC:.c=.o): CFLAGS += $(NO_FOLD)
$(addprefix host/,$(SRC:.c=.o)): HOST_CFLAGS += $(NO_FOLD) -Wno-stringop-truncation
