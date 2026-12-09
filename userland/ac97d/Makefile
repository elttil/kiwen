include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/ -I../libfsserver/ -I../libpci/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

OBJ=ac97d.o fsserver.o pci_client.o

ac97d: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

fsserver.o: ../libfsserver/fsserver.c
	$(CC) $(CFLAGS) -c $< -o $@

pci_client.o: ../libpci/pci_client.c
	$(CC) $(CFLAGS) -c $< -o $@

install: ac97d
	mkdir -p $(INSTALL_DIR)
	cp ac97d $(INSTALL_DIR)/
	mkdir -p $(SERVICES_DIR)/drivers/ac97d
	cp unit $(SERVICES_DIR)/drivers/ac97d/

clean:
	rm -f ac97d $(OBJ)
