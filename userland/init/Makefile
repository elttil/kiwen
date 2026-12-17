include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

# What is needed to reach the disk is linked into init's own image (via
# objcopy -I binary): each binary, and its unit as "<name>.unit".
OBJ=init.o unit.o services_blob.o

init: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

../ext2fsd/ext2fsd: FORCE
	$(MAKE) -C ../ext2fsd

../ahcid/ahcid: FORCE
	$(MAKE) -C ../ahcid

../usbd/usbd: FORCE
	$(MAKE) -C ../usbd

../virtio_blockd/virtio_blockd: FORCE
	$(MAKE) -C ../virtio_blockd

$(PACK_INITBLOB): $(PACK_INITBLOB).c
	cc -o $@ $<

services_blob.bin: ../ahcid/ahcid ../ext2fsd/ext2fsd ../usbd/usbd \
	  ../virtio_blockd/virtio_blockd \
	  ../ahcid/unit ../ext2fsd/unit ../usbd/unit ../virtio_blockd/unit \
	  $(PACK_INITBLOB)
	$(PACK_INITBLOB) services_blob.bin ahcid ../ahcid/ahcid \
	  ext2fsd ../ext2fsd/ext2fsd usbd ../usbd/usbd \
	  virtio_blockd ../virtio_blockd/virtio_blockd \
	  ahcid.unit ../ahcid/unit ext2fsd.unit ../ext2fsd/unit \
	  usbd.unit ../usbd/unit virtio_blockd.unit ../virtio_blockd/unit

services_blob.o: services_blob.bin
	$(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 services_blob.bin \
	  services_blob.o

FORCE:

install:
	mkdir -p $(INSTALL_DIR)
	cp init $(INSTALL_DIR)/

clean:
	rm -f init $(OBJ) services_blob.bin
