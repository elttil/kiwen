include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/ -I../libfsserver/ -I../libpci/ -I../libvirtio/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

OBJ=virtio_gpud.o virtio_gpu.o fsserver.o display_server.o pci_client.o virtio.o

virtio_gpud: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

fsserver.o: ../libfsserver/fsserver.c
	$(CC) $(CFLAGS) -c $< -o $@

display_server.o: ../libdisplay/display_server.c
	$(CC) $(CFLAGS) -c $< -o $@

pci_client.o: ../libpci/pci_client.c
	$(CC) $(CFLAGS) -c $< -o $@

virtio.o: ../libvirtio/virtio.c
	$(CC) $(CFLAGS) -c $< -o $@

install:
	mkdir -p $(INSTALL_DIR)
	cp virtio_gpud $(INSTALL_DIR)/
	mkdir -p $(SERVICES_DIR)/drivers/virtio_gpud
	cp unit $(SERVICES_DIR)/drivers/virtio_gpud/

clean:
	rm -f virtio_gpud $(OBJ)
