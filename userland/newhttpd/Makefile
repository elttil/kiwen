include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/ -I../libzap/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

# Kept separate from userland/httpd so the two can be benchmarked side by side.
OBJ=newhttpd.o zap.o

newhttpd: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

zap.o: ../libzap/libzap.c
	$(CC) $(CFLAGS) -c $< -o $@

install:
	mkdir -p $(INSTALL_DIR)
	cp newhttpd $(INSTALL_DIR)/

clean:
	rm -f newhttpd $(OBJ)
