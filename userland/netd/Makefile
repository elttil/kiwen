include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/ -I../libfsserver/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

OBJ=netd.o ethernet.o arp.o ipv4.o udp.o tcp.o net.o fsserver.o

netd: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

fsserver.o: ../libfsserver/fsserver.c
	$(CC) $(CFLAGS) -c $< -o $@

install: netd
	mkdir -p $(INSTALL_DIR)
	cp netd $(INSTALL_DIR)/
	mkdir -p $(SERVICES_DIR)/generic/netd
	cp unit $(SERVICES_DIR)/generic/netd/

clean:
	rm -f netd $(OBJ)
