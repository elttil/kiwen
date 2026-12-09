include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/ -I../libfsserver/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

# Lives on the ext2 disk; guisetup spawns it.
OBJ=wmx.o fsserver.o gfx_client.o

wmx: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

fsserver.o: ../libfsserver/fsserver.c
	$(CC) $(CFLAGS) -c $< -o $@

# wmx is a libgfx client too: given a window, it composites into that.
gfx_client.o: ../libgfx/gfx_client.c
	$(CC) $(CFLAGS) -c $< -o $@

install: wmx
	mkdir -p $(INSTALL_DIR)
	cp wmx $(INSTALL_DIR)/

clean:
	rm -f wmx $(OBJ)
