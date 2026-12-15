include ../../meta/make_env

# libwayland for Salsola, built by thirdparty/wayland/build.sh.
WAYLAND=../../thirdparty/wayland/build/salsola/prefix
SCANNER=../../thirdparty/wayland/build/linux/prefix/bin/wayland-scanner
XDG_SHELL=../wlcomp/protocol/xdg-shell.xml

CFLAGS+=-I../../sysroot/usr/include/ -I$(WAYLAND)/include -I.
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/ -L$(WAYLAND)/lib
LDLIBS=-lwayland-client -lffi -lm

OBJ=main.o panel.o model.o ui.o ui_font_atlas.o ui_font_fontd.o backend_gfx.o gfx_client.o xdg-shell-protocol.o theme.o

sysmon: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS) $(LDLIBS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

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

gfx_client.o: ../libgfx/gfx_client.c xdg-shell-client-protocol.h
	$(CC) $(CFLAGS) -c $< -o $@

xdg-shell-client-protocol.h: $(XDG_SHELL)
	$(SCANNER) client-header $< $@

xdg-shell-protocol.c: $(XDG_SHELL)
	$(SCANNER) private-code $< $@

install: sysmon
	mkdir -p $(INSTALL_DIR)
	cp sysmon $(INSTALL_DIR)/

clean:
	rm -f sysmon $(OBJ) xdg-shell-client-protocol.h xdg-shell-protocol.c
