include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/ -I../libfsserver/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

OBJ=ntpd.o zap.o

ntpd: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

zap.o: ../libzap/libzap.c
	$(CC) $(CFLAGS) -c $< -o $@

install: ntpd
	mkdir -p $(INSTALL_DIR)
	cp ntpd $(INSTALL_DIR)/
	mkdir -p $(SERVICES_DIR)/generic/ntpd
	cp unit $(SERVICES_DIR)/generic/ntpd/

clean:
	rm -f ntpd $(OBJ)
