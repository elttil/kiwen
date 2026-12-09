include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/ -I../libfsserver/ -I../libpci/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

OBJ=ahcid.o fsserver.o pci_client.o

ahcid: $(OBJ)
	$(CC) -o $@ $^ $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

fsserver.o: ../libfsserver/fsserver.c
	$(CC) $(CFLAGS) -c $< -o $@

pci_client.o: ../libpci/pci_client.c
	$(CC) $(CFLAGS) -c $< -o $@

install:
	mkdir -p $(INSTALL_DIR)
	cp ahcid $(INSTALL_DIR)/

clean:
	rm -f ahcid $(OBJ)
