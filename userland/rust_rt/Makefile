include ../../meta/make_env

# rustc's target spec (crt_objects.rs, pre_salsola()) links the installed path below.

all: crt0.o

crt0.o: crt0.s
	$(CC) -c crt0.s -o crt0.o

install: crt0.o
	mkdir -p ../../sysroot/lib/
	cp crt0.o ../../sysroot/lib/rust_crt0.o

clean:
	rm -f crt0.o
