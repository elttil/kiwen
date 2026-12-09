include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/ -I../libfsserver/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

# Lives on the ext2 disk, spawned by init. stb_truetype comes in
# through this one object and nowhere else in the system.
OBJ=fontd.o fsserver.o

fontd: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

fsserver.o: ../libfsserver/fsserver.c
	$(CC) $(CFLAGS) -c $< -o $@

install: fontd
	mkdir -p $(INSTALL_DIR)
	cp fontd $(INSTALL_DIR)/
	mkdir -p $(SERVICES_DIR)/generic/fontd
	cp unit $(SERVICES_DIR)/generic/fontd/

clean:
	rm -f fontd $(OBJ)
