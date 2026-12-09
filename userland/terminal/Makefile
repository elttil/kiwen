include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/ -I../libfsserver/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

# Lives on the ext2 disk; wmx spawns it.
OBJ=terminal.o fsserver.o gfx_client.o ui.o ui_font_atlas.o ui_font_fontd.o backend_gfx.o

terminal: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

fsserver.o: ../libfsserver/fsserver.c
	$(CC) $(CFLAGS) -c $< -o $@

gfx_client.o: ../libgfx/gfx_client.c
	$(CC) $(CFLAGS) -c $< -o $@

# libui, for fontd's shared glyphs and the settings panel's widgets.
ui.o: ../libui/ui.c
	$(CC) $(CFLAGS) -c $< -o $@

ui_font_atlas.o: ../libui/ui_font_atlas.c
	$(CC) $(CFLAGS) -c $< -o $@

ui_font_fontd.o: ../libui/ui_font_fontd.c
	$(CC) $(CFLAGS) -c $< -o $@

backend_gfx.o: ../libui/backend_gfx.c
	$(CC) $(CFLAGS) -c $< -o $@

install: terminal
	mkdir -p $(INSTALL_DIR)
	cp terminal $(INSTALL_DIR)/

clean:
	rm -f terminal $(OBJ)
