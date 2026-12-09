include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/ -I../libfsserver/ -I../libpci/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

OBJ=rtl8139d.o fsserver.o pci_client.o

rtl8139d: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

fsserver.o: ../libfsserver/fsserver.c
	$(CC) $(CFLAGS) -c $< -o $@

pci_client.o: ../libpci/pci_client.c
	$(CC) $(CFLAGS) -c $< -o $@

install:
	mkdir -p $(INSTALL_DIR)
	cp rtl8139d $(INSTALL_DIR)/
	mkdir -p $(SERVICES_DIR)/drivers/rtl8139d
	cp unit $(SERVICES_DIR)/drivers/rtl8139d/

clean:
	rm -f rtl8139d $(OBJ)
