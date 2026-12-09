include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/ -I../libfsserver/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

OBJ=usaged.o fsserver.o

usaged: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

fsserver.o: ../libfsserver/fsserver.c
	$(CC) $(CFLAGS) -c $< -o $@

install: usaged
	mkdir -p $(INSTALL_DIR)
	cp usaged $(INSTALL_DIR)/
	mkdir -p $(SERVICES_DIR)/generic/usaged
	cp unit $(SERVICES_DIR)/generic/usaged/

clean:
	rm -f usaged $(OBJ)
