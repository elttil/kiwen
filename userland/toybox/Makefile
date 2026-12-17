include ../../meta/make_env

# toybox (https://landley.net/toybox) 0.8.15, forked from thirdparty/toybox at
# commit c14ac302. Only the toys in toys/ are built. A toy is pulled in by
# copying its file from thirdparty/toybox/toys/ into the same directory here.
# toys/salsola/ holds the commands written for Salsola.
# lib/ holds only what builds against libc; see lib/portability.h for what
# was left out.
#
# The build is toybox's own. scripts/genconfig.sh writes .config, turning on
# every toy in toys/ that defaults to on. scripts/make.sh writes the headers
# in generated/ from .config and the toys, then compiles and links.
export CC
export HOSTCC=cc
export CFLAGS+=-I../../sysroot/usr/include/
export LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/
# make.sh's default OPTIMIZE without -Os, so the -O level is make_env's.
export OPTIMIZE=-ffunction-sections -fdata-sections -fno-asynchronous-unwind-tables -fno-strict-aliasing
# Keep the debug info, as the other programs do.
export NOSTRIP=1

toybox: .config FORCE
	scripts/make.sh

.config: Config.in toys/*/*.c
	scripts/genconfig.sh -d

# instlist is a host program that prints the name of every command in the
# build, one per line.
generated/unstripped/instlist: toybox
	$(HOSTCC) -I . scripts/install.c -o $@

install: toybox generated/unstripped/instlist
	mkdir -p $(INSTALL_DIR)
	cp -f toybox $(INSTALL_DIR)/
	for c in $$(generated/unstripped/instlist); do \
		ln -f $(INSTALL_DIR)/toybox $(INSTALL_DIR)/$$c || exit 1; \
	done

clean:
	rm -rf toybox generated .config .singlemake

FORCE:
