include ../../meta/make_env

#CC=x86_64-salsola-gcc
#CFLAGS=-Wall -Wextra -pedantic -Wimplicit-fallthrough -g -O0
CFLAGS+=-DMINIBOX -Wall -Wextra -pedantic -Wimplicit-fallthrough -g -O3 -flto -DUSE_ARENA -I../../sysroot/usr/include/
#CFLAGS=-DMINIBOX -Wall -Wextra -pedantic -Wimplicit-fallthrough -g -O3 -flto
LDFLAGS+=-O3 -flto -B../../sysroot/lib/ -L../../sysroot/lib/
#OBJ=minibox.o utilities/cat.o utilities/echo.o utilities/yes.o utilities/minibox.o utilities/ascii.o utilities/wc.o utilities/init.o utilities/ls.o utilities/touch.o utilities/sh/sh.o utilities/sh/lexer.o utilities/sh/ast.o utilities/kill.o utilities/sha1sum.o utilities/rdate.o utilities/true.o utilities/false.o utilities/lock.o utilities/mkdir.o
#OBJ=minibox.o utilities/cat.o utilities/echo.o utilities/yes.o utilities/minibox.o utilities/ascii.o utilities/wc.o utilities/init.o utilities/ls.o utilities/touch.o utilities/sh/sh.o utilities/sh/lexer.o utilities/sh/ast.o utilities/kill.o utilities/sha1sum.o utilities/true.o utilities/false.o utilities/lock.o utilities/mkdir.o
OBJ=minibox.o utilities/cat.o utilities/echo.o utilities/yes.o utilities/minibox.o utilities/ascii.o utilities/wc.o utilities/sh/sh.o utilities/sh/lexer.o utilities/sh/ast.o utilities/sh/complete.o utilities/sha1sum.o utilities/true.o utilities/false.o utilities/ls.o utilities/head.o utilities/clear.o utilities/pwd.o utilities/sync.o utilities/top.o utilities/ps.o utilities/dmesg.o
minibox: $(OBJ)
	$(CC) -o $@ $^ $(CFLAGS) $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

install:
	mkdir -p $(INSTALL_DIR)
	cp minibox $(INSTALL_DIR)/
	mkdir -p $(SERVICES_DIR)/generic/sh
	cp unit $(SERVICES_DIR)/generic/sh/
	cd $(INSTALL_DIR)
	ln -f $(INSTALL_DIR)/minibox $(INSTALL_DIR)/ascii
	ln -f $(INSTALL_DIR)/minibox $(INSTALL_DIR)/true
	ln -f $(INSTALL_DIR)/minibox $(INSTALL_DIR)/false
	ln -f $(INSTALL_DIR)/minibox $(INSTALL_DIR)/cat
	ln -f $(INSTALL_DIR)/minibox $(INSTALL_DIR)/echo
	ln -f $(INSTALL_DIR)/minibox $(INSTALL_DIR)/yes
	ln -f $(INSTALL_DIR)/minibox $(INSTALL_DIR)/sh
	ln -f $(INSTALL_DIR)/minibox $(INSTALL_DIR)/ls
	ln -f $(INSTALL_DIR)/minibox $(INSTALL_DIR)/sha1sum
	ln -f $(INSTALL_DIR)/minibox $(INSTALL_DIR)/head
	ln -f $(INSTALL_DIR)/minibox $(INSTALL_DIR)/clear
	ln -f $(INSTALL_DIR)/minibox $(INSTALL_DIR)/wc
	ln -f $(INSTALL_DIR)/minibox $(INSTALL_DIR)/pwd
	ln -f $(INSTALL_DIR)/minibox $(INSTALL_DIR)/sync
	ln -f $(INSTALL_DIR)/minibox $(INSTALL_DIR)/top
	ln -f $(INSTALL_DIR)/minibox $(INSTALL_DIR)/ps
	ln -f $(INSTALL_DIR)/minibox $(INSTALL_DIR)/dmesg

clean:
	rm minibox $(OBJ)
