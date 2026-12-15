include ../../meta/make_env

# libwayland for Salsola, built by thirdparty/wayland/build.sh.
WAYLAND=../../thirdparty/wayland/build/salsola/prefix
SCANNER=../../thirdparty/wayland/build/linux/prefix/bin/wayland-scanner
XDG_SHELL=../wlcomp/protocol/xdg-shell.xml

CFLAGS+=-I../../sysroot/usr/include/ -I$(WAYLAND)/include -I.
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/ -L$(WAYLAND)/lib
LDLIBS=-lwayland-client -lffi -lm

OBJ=siv.o image_decoder.o gfx_client.o xdg-shell-protocol.o ui.o theme.o \
	ui_window_args.o ui_font_atlas.o ui_font_fontd.o backend_gfx.o

siv: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS) $(LDLIBS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

image_decoder.o: ../libimage/image_decoder.c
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

ui_window_args.o: ../libui/ui_window_args.c
	$(CC) $(CFLAGS) -c $< -o $@

ui_font_atlas.o: ../libui/ui_font_atlas.c
	$(CC) $(CFLAGS) -c $< -o $@

ui_font_fontd.o: ../libui/ui_font_fontd.c
	$(CC) $(CFLAGS) -c $< -o $@

backend_gfx.o: ../libui/backend_gfx.c
	$(CC) $(CFLAGS) -c $< -o $@

install: siv
	mkdir -p $(INSTALL_DIR)
	cp siv $(INSTALL_DIR)/

clean:
	rm -f siv $(OBJ) xdg-shell-client-protocol.h xdg-shell-protocol.c
