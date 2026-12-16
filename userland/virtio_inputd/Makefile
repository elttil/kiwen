include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/ -I../libfsserver/ -I../libpci/ -I../libvirtio/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

OBJ=virtio_inputd.o fsserver.o pci_client.o virtio.o

virtio_inputd: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

fsserver.o: ../libfsserver/fsserver.c
	$(CC) $(CFLAGS) -c $< -o $@

pci_client.o: ../libpci/pci_client.c
	$(CC) $(CFLAGS) -c $< -o $@

virtio.o: ../libvirtio/virtio.c
	$(CC) $(CFLAGS) -c $< -o $@

# One unit copy per device: a unit drives one, and init hands each copy the
# next device not yet taken.
install:
	mkdir -p $(INSTALL_DIR)
	cp virtio_inputd $(INSTALL_DIR)/
	for i in 0 1 2 3; do \
	  mkdir -p $(SERVICES_DIR)/drivers/virtio_inputd$$i; \
	  cp unit $(SERVICES_DIR)/drivers/virtio_inputd$$i/; \
	done

clean:
	rm -f virtio_inputd $(OBJ)
