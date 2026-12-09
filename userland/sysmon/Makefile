include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

# Lives on the real ext2 disk, spawned by wmx like settings.
OBJ=main.o panel.o model.o ui.o ui_font_atlas.o ui_font_fontd.o backend_gfx.o gfx_client.o

sysmon: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

ui.o: ../libui/ui.c
	$(CC) $(CFLAGS) -c $< -o $@

ui_font_atlas.o: ../libui/ui_font_atlas.c
	$(CC) $(CFLAGS) -c $< -o $@

ui_font_fontd.o: ../libui/ui_font_fontd.c
	$(CC) $(CFLAGS) -c $< -o $@

backend_gfx.o: ../libui/backend_gfx.c
	$(CC) $(CFLAGS) -c $< -o $@

gfx_client.o: ../libgfx/gfx_client.c
	$(CC) $(CFLAGS) -c $< -o $@

install: sysmon
	mkdir -p $(INSTALL_DIR)
	cp sysmon $(INSTALL_DIR)/

clean:
	rm -f sysmon $(OBJ)
