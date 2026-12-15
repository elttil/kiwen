include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/ -I../libfsserver/ -I../libpci/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

OBJ=i915d.o fsserver.o pci_client.o display_server.o

i915d: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

fsserver.o: ../libfsserver/fsserver.c
	$(CC) $(CFLAGS) -c $< -o $@

pci_client.o: ../libpci/pci_client.c
	$(CC) $(CFLAGS) -c $< -o $@

display_server.o: ../libdisplay/display_server.c
	$(CC) $(CFLAGS) -c $< -o $@

install: i915d
	mkdir -p $(INSTALL_DIR)
	cp i915d $(INSTALL_DIR)/
	mkdir -p $(SERVICES_DIR)/drivers/i915d
	cp unit $(SERVICES_DIR)/drivers/i915d/

clean:
	rm -f i915d $(OBJ)
