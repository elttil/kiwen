include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/ -I../libfsserver/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

OBJ=guisetup.o fsserver.o

guisetup: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

fsserver.o: ../libfsserver/fsserver.c
	$(CC) $(CFLAGS) -c $< -o $@

install:
	mkdir -p $(INSTALL_DIR)
	cp guisetup $(INSTALL_DIR)/
	mkdir -p $(SERVICES_DIR)/generic/guisetup
	cp unit $(SERVICES_DIR)/generic/guisetup/

clean:
	rm -f guisetup $(OBJ)
