include ../../meta/make_env

# libwayland for Salsola, built by thirdparty/wayland/build.sh.
WAYLAND=../../thirdparty/wayland/build/salsola/prefix
SCANNER=../../thirdparty/wayland/build/linux/prefix/bin/wayland-scanner
BACKGROUND=../wlcomp/protocol/kiwen-background.xml

CFLAGS+=-I../../sysroot/usr/include/ -I$(WAYLAND)/include -I.
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/ -L$(WAYLAND)/lib
LDLIBS=-lwayland-client -lffi -lm

OBJ=wallpaper.o image_decoder.o kiwen-background-protocol.o theme.o

wallpaper: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS) $(LDLIBS)

wallpaper.o: kiwen-background-client-protocol.h

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

image_decoder.o: ../libimage/image_decoder.c
	$(CC) $(CFLAGS) -c $< -o $@

theme.o: ../libtheme/theme.c
	$(CC) $(CFLAGS) -c $< -o $@

kiwen-background-client-protocol.h: $(BACKGROUND)
	$(SCANNER) client-header $< $@

kiwen-background-protocol.c: $(BACKGROUND)
	$(SCANNER) private-code $< $@

install: wallpaper
	mkdir -p $(INSTALL_DIR)
	cp wallpaper $(INSTALL_DIR)/
	mkdir -p $(SERVICES_DIR)/generic/wallpaper
	cp unit $(SERVICES_DIR)/generic/wallpaper/

clean:
	rm -f wallpaper $(OBJ) kiwen-background-client-protocol.h \
		kiwen-background-protocol.c
