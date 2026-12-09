include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/ -I../libfsserver/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

OBJ=clockd.o zap.o

clockd: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

zap.o: ../libzap/libzap.c
	$(CC) $(CFLAGS) -c $< -o $@

install: clockd
	mkdir -p $(INSTALL_DIR)
	cp clockd $(INSTALL_DIR)/
	mkdir -p $(SERVICES_DIR)/generic/clockd
	cp unit $(SERVICES_DIR)/generic/clockd/

clean:
	rm -f clockd $(OBJ)
