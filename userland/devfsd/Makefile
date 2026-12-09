include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/ -I../libfsserver/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

OBJ=devfsd.o fsserver.o

devfsd: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

fsserver.o: ../libfsserver/fsserver.c
	$(CC) $(CFLAGS) -c $< -o $@

install: devfsd
	mkdir -p $(INSTALL_DIR)
	cp devfsd $(INSTALL_DIR)/
	mkdir -p $(SERVICES_DIR)/generic/devfsd
	cp unit $(SERVICES_DIR)/generic/devfsd/

clean:
	rm -f devfsd $(OBJ)
