include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

OBJ=fbd.o display_server.o

fbd: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

display_server.o: ../libdisplay/display_server.c
	$(CC) $(CFLAGS) -c $< -o $@

install:
	mkdir -p $(INSTALL_DIR)
	cp fbd $(INSTALL_DIR)/
	mkdir -p $(SERVICES_DIR)/drivers/fbd
	cp unit $(SERVICES_DIR)/drivers/fbd/

clean:
	rm -f fbd $(OBJ)
