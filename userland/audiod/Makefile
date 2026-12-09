include ../../meta/make_env

CFLAGS+=-I../../sysroot/usr/include/ -I../libfsserver/
LDFLAGS+=-B../../sysroot/lib/ -L../../sysroot/lib/

OBJ=audiod.o fsserver.o audio_client.o

audiod: $(OBJ)
	$(CC) -o $@ $(OBJ) $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

fsserver.o: ../libfsserver/fsserver.c
	$(CC) $(CFLAGS) -c $< -o $@

audio_client.o: ../libaudio/audio_client.c
	$(CC) $(CFLAGS) -c $< -o $@

install: audiod
	mkdir -p $(INSTALL_DIR)
	cp audiod $(INSTALL_DIR)/
	mkdir -p $(SERVICES_DIR)/generic/audiod
	cp unit $(SERVICES_DIR)/generic/audiod/

clean:
	rm -f audiod $(OBJ)
