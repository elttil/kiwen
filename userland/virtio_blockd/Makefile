include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/ -I../libfsserver/ -I../libpci/ -I../libvirtio/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

OBJ=virtio_blockd.o fsserver.o pci_client.o virtio.o

virtio_blockd: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

fsserver.o: ../libfsserver/fsserver.c
	$(CC) $(CFLAGS) -c $< -o $@

pci_client.o: ../libpci/pci_client.c
	$(CC) $(CFLAGS) -c $< -o $@

virtio.o: ../libvirtio/virtio.c
	$(CC) $(CFLAGS) -c $< -o $@

install:
	mkdir -p $(INSTALL_DIR)
	cp virtio_blockd $(INSTALL_DIR)/

clean:
	rm -f virtio_blockd $(OBJ)
