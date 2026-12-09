include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/ -I../libfsserver/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

OBJ=cmos.o zap.o

cmosd: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

zap.o: ../libzap/libzap.c
	$(CC) $(CFLAGS) -c $< -o $@

install: cmosd
	mkdir -p $(INSTALL_DIR)
	cp cmosd $(INSTALL_DIR)/
	mkdir -p $(SERVICES_DIR)/drivers/cmosd
	cp unit $(SERVICES_DIR)/drivers/cmosd/

clean:
	rm -f cmosd $(OBJ)
