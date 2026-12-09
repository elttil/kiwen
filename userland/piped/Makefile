include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/ -I../libfsserver/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

OBJ=piped.o fsserver.o

piped: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

fsserver.o: ../libfsserver/fsserver.c
	$(CC) $(CFLAGS) -c $< -o $@

install: piped
	mkdir -p $(INSTALL_DIR)
	cp piped $(INSTALL_DIR)/
	mkdir -p $(SERVICES_DIR)/generic/piped
	cp unit $(SERVICES_DIR)/generic/piped/

clean:
	rm -f piped $(OBJ)
