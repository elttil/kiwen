include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

OBJ=imagedec.o

imagedec: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

install: imagedec
	mkdir -p $(INSTALL_DIR)
	cp imagedec $(INSTALL_DIR)/

clean:
	rm -f imagedec $(OBJ)
