include ../../meta/make_env

# libwayland for Salsola, built by thirdparty/wayland/build.sh.
WAYLAND=../../thirdparty/wayland/build/salsola/prefix
SCANNER=../../thirdparty/wayland/build/linux/prefix/bin/wayland-scanner

CFLAGS+=-I../../sysroot/usr/include/ -I$(WAYLAND)/include -I.
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/ -L$(WAYLAND)/lib
LDLIBS=-lwayland-server -lffi -lm

OBJ=wlcomp.o platform_salsola.o keymap.o theme.o xdg-shell-protocol.o \
	viewporter-protocol.o kiwen-background-protocol.o kiwen-bar-protocol.o

wlcomp: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS) $(LDLIBS)

wlcomp.o: xdg-shell-server-protocol.h viewporter-server-protocol.h \
	kiwen-background-server-protocol.h kiwen-bar-server-protocol.h

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

theme.o: ../libtheme/theme.c
	$(CC) $(CFLAGS) -c $< -o $@

xdg-shell-server-protocol.h: protocol/xdg-shell.xml
	$(SCANNER) server-header $< $@

xdg-shell-protocol.c: protocol/xdg-shell.xml
	$(SCANNER) private-code $< $@

viewporter-server-protocol.h: protocol/viewporter.xml
	$(SCANNER) server-header $< $@

viewporter-protocol.c: protocol/viewporter.xml
	$(SCANNER) private-code $< $@

kiwen-background-server-protocol.h: protocol/kiwen-background.xml
	$(SCANNER) server-header $< $@

kiwen-background-protocol.c: protocol/kiwen-background.xml
	$(SCANNER) private-code $< $@

kiwen-bar-server-protocol.h: protocol/kiwen-bar.xml
	$(SCANNER) server-header $< $@

kiwen-bar-protocol.c: protocol/kiwen-bar.xml
	$(SCANNER) private-code $< $@

install: wlcomp
	mkdir -p $(INSTALL_DIR)
	cp wlcomp $(INSTALL_DIR)/
	mkdir -p $(SERVICES_DIR)/generic/wlcomp
	cp unit $(SERVICES_DIR)/generic/wlcomp/

clean:
	rm -f wlcomp $(OBJ) xdg-shell-server-protocol.h xdg-shell-protocol.c \
		viewporter-server-protocol.h viewporter-protocol.c \
		kiwen-background-server-protocol.h kiwen-background-protocol.c \
		kiwen-bar-server-protocol.h kiwen-bar-protocol.c
