include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

OBJ=wallpaper.o image_decoder.o

wallpaper: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

image_decoder.o: ../libimage/image_decoder.c
	$(CC) $(CFLAGS) -c $< -o $@

install: wallpaper
	mkdir -p $(INSTALL_DIR)
	cp wallpaper $(INSTALL_DIR)/

clean:
	rm -f wallpaper $(OBJ)
