include ../../meta/make_env

# oksh 7.9 (https://github.com/ibara/oksh) with the Salsola changes applied.
# pconfig.h is what its configure generated for Salsola.
#
# libncurses for Salsola is built by thirdparty/ncurses/build.sh and installed
# into the sysroot by its install.sh. oksh calls tputs() from x_redraw() even
# with NO_CURSES, so it is needed either way.
CFLAGS+=-DEMACS -DVI -D_GNU_SOURCE -w -I. -I../../sysroot/usr/include/ -I../../sysroot/usr/local/include/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/ -L../../sysroot/usr/local/lib/
LDLIBS=-lncurses

OBJ=alloc.o asprintf.o c_ksh.o c_sh.o c_test.o c_ulimit.o edit.o \
	emacs.o eval.o exec.o expr.o history.o io.o jobs.o lex.o mail.o \
	main.o misc.o path.o shf.o syn.o table.o trap.o tree.o tty.o var.o \
	version.o vi.o confstr.o reallocarray.o siglist.o signame.o \
	strlcat.o strlcpy.o strtonum.o unvis.o vis.o issetugid.o

oksh: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS) $(LDLIBS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

install: oksh
	mkdir -p $(INSTALL_DIR)
	cp oksh $(INSTALL_DIR)/
	ln -f $(INSTALL_DIR)/oksh $(INSTALL_DIR)/sh
	mkdir -p $(INSTALL_DIR)/../etc
	cp profile $(INSTALL_DIR)/../etc/profile

clean:
	rm -f oksh $(OBJ)
