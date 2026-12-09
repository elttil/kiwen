include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

OBJ=siv.o image_decoder.o gfx_client.o ui.o ui_window_args.o ui_font_atlas.o \
	ui_font_fontd.o backend_gfx.o

siv: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

image_decoder.o: ../libimage/image_decoder.c
	$(CC) $(CFLAGS) -c $< -o $@

gfx_client.o: ../libgfx/gfx_client.c
	$(CC) $(CFLAGS) -c $< -o $@

ui.o: ../libui/ui.c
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
	rm -f siv $(OBJ)
