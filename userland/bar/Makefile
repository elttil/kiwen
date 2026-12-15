include ../../meta/make_env

# libwayland for Salsola, built by thirdparty/wayland/build.sh.
WAYLAND=../../thirdparty/wayland/build/salsola/prefix
SCANNER=../../thirdparty/wayland/build/linux/prefix/bin/wayland-scanner
BAR=../wlcomp/protocol/kiwen-bar.xml

CFLAGS+=-I../../sysroot/usr/include/ -I$(WAYLAND)/include -I.
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/ -L$(WAYLAND)/lib
LDLIBS=-lwayland-client -lffi -lm

OBJ=bar.o ui.o ui_font_atlas.o ui_font_fontd.o kiwen-bar-protocol.o theme.o

bar: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS) $(LDLIBS)

bar.o: kiwen-bar-client-protocol.h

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

kiwen-bar-client-protocol.h: $(BAR)
	$(SCANNER) client-header $< $@

kiwen-bar-protocol.c: $(BAR)
	$(SCANNER) private-code $< $@

install: bar
	mkdir -p $(INSTALL_DIR)
	cp bar $(INSTALL_DIR)/
	mkdir -p $(SERVICES_DIR)/generic/bar
	cp unit $(SERVICES_DIR)/generic/bar/

clean:
	rm -f bar $(OBJ) kiwen-bar-client-protocol.h kiwen-bar-protocol.c
