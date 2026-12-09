include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/ -I../libfsserver/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

OBJ=fbd.o fsserver.o gfx_screen.o

fbd: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

fsserver.o: ../libfsserver/fsserver.c
	$(CC) $(CFLAGS) -c $< -o $@

gfx_screen.o: ../libgfx/gfx_screen.c
	$(CC) $(CFLAGS) -c $< -o $@

install:
	mkdir -p $(INSTALL_DIR)
	cp fbd $(INSTALL_DIR)/
	mkdir -p $(SERVICES_DIR)/drivers/fbd
	cp unit $(SERVICES_DIR)/drivers/fbd/

clean:
	rm -f fbd $(OBJ)
