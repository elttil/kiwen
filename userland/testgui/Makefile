include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

OBJ=testgui.o gfx_client.o

testgui: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

gfx_client.o: ../libgfx/gfx_client.c
	$(CC) $(CFLAGS) -c $< -o $@

install: testgui
	mkdir -p $(INSTALL_DIR)
	cp testgui $(INSTALL_DIR)/

clean:
	rm -f testgui $(OBJ)
