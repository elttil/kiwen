include ../../meta/make_env

# libwayland for Salsola, built by thirdparty/wayland/build.sh.
WAYLAND=../../thirdparty/wayland/build/salsola/prefix
SCANNER=../../thirdparty/wayland/build/linux/prefix/bin/wayland-scanner
XDG_SHELL=../wlcomp/protocol/xdg-shell.xml

CFLAGS+=-I../../sysroot/usr/include/ -I$(WAYLAND)/include -I.
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/ -L$(WAYLAND)/lib
LDLIBS=-lwayland-client -lffi -lm

OBJ=testgui.o gfx_client.o xdg-shell-protocol.o

testgui: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS) $(LDLIBS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

gfx_client.o: ../libgfx/gfx_client.c xdg-shell-client-protocol.h
	$(CC) $(CFLAGS) -c $< -o $@

xdg-shell-client-protocol.h: $(XDG_SHELL)
	$(SCANNER) client-header $< $@

xdg-shell-protocol.c: $(XDG_SHELL)
	$(SCANNER) private-code $< $@

install: testgui
	mkdir -p $(INSTALL_DIR)
	cp testgui $(INSTALL_DIR)/

clean:
	rm -f testgui $(OBJ) xdg-shell-client-protocol.h xdg-shell-protocol.c
