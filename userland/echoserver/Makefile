include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

OBJ=echoserver.o

echoserver: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

install:
	mkdir -p $(INSTALL_DIR)
	cp echoserver $(INSTALL_DIR)/
	mkdir -p $(SERVICES_DIR)/generic/echoserver
	cp unit $(SERVICES_DIR)/generic/echoserver/

clean:
	rm -f echoserver $(OBJ)
