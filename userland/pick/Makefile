include ../../meta/make_env

# libwayland for Salsola, built by thirdparty/wayland/build.sh.
WAYLAND=../../thirdparty/wayland/build/salsola/prefix
SCANNER=../../thirdparty/wayland/build/linux/prefix/bin/wayland-scanner
XDG_SHELL=../wlcomp/protocol/xdg-shell.xml

CFLAGS+=-I../../sysroot/usr/include/ -I$(WAYLAND)/include -I.
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/ -L$(WAYLAND)/lib
LDLIBS=-lwayland-client -lffi -lm

OBJ=pick.o gfx_client.o xdg-shell-protocol.o ui.o theme.o ui_font_atlas.o \
	ui_font_fontd.o backend_gfx.o

pick: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS) $(LDLIBS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

gfx_client.o: ../libgfx/gfx_client.c xdg-shell-client-protocol.h
	$(CC) $(CFLAGS) -c $< -o $@

xdg-shell-client-protocol.h: $(XDG_SHELL)
	$(SCANNER) client-header $< $@

xdg-shell-protocol.c: $(XDG_SHELL)
	$(SCANNER) private-code $< $@

ui.o: ../libui/ui.c
	$(CC) $(CFLAGS) -c $< -o $@

theme.o: ../libtheme/theme.c
	$(CC) $(CFLAGS) -c $< -o $@

ui_font_atlas.o: ../libui/ui_font_atlas.c
	$(CC) $(CFLAGS) -c $< -o $@

ui_font_fontd.o: ../libui/ui_font_fontd.c
	$(CC) $(CFLAGS) -c $< -o $@

backend_gfx.o: ../libui/backend_gfx.c
	$(CC) $(CFLAGS) -c $< -o $@

install: pick
	mkdir -p $(INSTALL_DIR)
	cp pick $(INSTALL_DIR)/
	# cp keeps the mode of a file already there; oksh runs only what has x.
	install -m 755 launch switch-theme $(INSTALL_DIR)/

clean:
	rm -f pick $(OBJ) xdg-shell-client-protocol.h xdg-shell-protocol.c
