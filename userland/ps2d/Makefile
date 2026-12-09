include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/ -I../libfsserver/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

OBJ=ps2d.o fsserver.o

ps2d: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

fsserver.o: ../libfsserver/fsserver.c
	$(CC) $(CFLAGS) -c $< -o $@

install:
	mkdir -p $(INSTALL_DIR)
	cp ps2d $(INSTALL_DIR)/
	mkdir -p $(SERVICES_DIR)/drivers/ps2d
	cp unit $(SERVICES_DIR)/drivers/ps2d/

clean:
	rm -f ps2d $(OBJ)
