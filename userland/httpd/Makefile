include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

OBJ=httpd.o

httpd: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

install:
	mkdir -p $(INSTALL_DIR)
	cp httpd $(INSTALL_DIR)/

clean:
	rm -f httpd $(OBJ)
