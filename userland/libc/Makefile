include ../../meta/make_env
CC="x86_64-salsola-gcc"
AR="x86_64-salsola-ar"
AS="x86_64-salsola-as"
# No -mgeneral-regs-only: the kernel saves FPU/SSE state per task.
CFLAGS = -ggdb -nostdlib -ffreestanding -O2 -ffreestanding -Wall -Wextra -pedantic -Werror -I./include/ -I./musl/include/ -static -I../../include/ -fPIE
STDIO_OBJ=stdio/flush_all.o stdio/dprintf.o stdio/fgets.o stdio/fseek.o stdio/printf.o stdio/sprintf.o stdio/fclose.o stdio/fileno.o stdio/fsetpos.o stdio/putc.o stdio/stdin.o stdio/fdopen.o stdio/fopen.o stdio/ftell.o stdio/putchar.o stdio/tmpfile.o stdio/feof.o stdio/fprintf.o stdio/fwrite.o stdio/puts.o stdio/tmpnam.o stdio/ferror.o stdio/fputc.o stdio/getchar.o stdio/remove.o stdio/ungetc.o stdio/fflush.o stdio/fputs.o stdio/getdelim.o stdio/rename.o stdio/vdprintf.o stdio/fread.o stdio/getline.o stdio/setvbuf.o stdio/vfprintf.o stdio/fmt_fp.o stdio/fgetpos.o stdio/fscanf.o stdio/open_memstream.o stdio/snprintf.o stdio/vprintf.o stdio/perror.o stdio/fgetc.o stdio/clearerr.o stdio/rewind.o stdio/getc.o stdio/scanf.o stdio/setbuf.o stdio/freopen.o stdio/fseeko.o stdio/flockfile.o
STDLIB_OBJ=stdlib/setenv.o stdlib/getenv.o stdlib/exit.o stdlib/atoi.o stdlib/strtol.o stdlib/strtoll.o stdlib/strtoul.o stdlib/atof.o stdlib/strtod.o stdlib/system.o stdlib/rand.o stdlib/srand.o stdlib/bsearch.o stdlib/llabs.o stdlib/labs.o stdlib/strtoull.o stdlib/imaxabs.o stdlib/imaxdiv.o stdlib/qsort.o stdlib/abort.o stdlib/abs.o \
    stdlib/atexit.o stdlib/atol.o stdlib/atoll.o stdlib/mbstowcs.o stdlib/mkstemp.o stdlib/div.o stdlib/mb.o stdlib/_Exit.o stdlib/realpath.o
STRING_OBJ=string/memchr.o string/memcmp.o string/memcpy.o string/memmove.o string/memset.o string/sscanf.o string/strcasecmp.o string/strcat.o string/strchr.o string/strcmp.o string/strcpy.o string/strcspn.o string/strdup.o string/strlcpy.o string/strlen.o string/strncasecmp.o string/strncmp.o string/strncpy.o string/strndup.o string/strnlen.o string/strpbrk.o string/strrchr.o string/strspn.o string/strstr.o string/strtok.o string/strerror.o string/memcpy_v.o string/memset_v.o string/strncat.o string/strcoll.o string/strxfrm.o
ERRNO_OBJ=errno/error_to_errno.o errno/error_name.o errno/errno.o
FCNTL_OBJ=fcntl/ipc_control.o fcntl/open.o fcntl/openat.o fcntl/open_retry.o fcntl/fcntl.o
TIME_OBJ=time/difftime.o time/clock.o time/mktime.o time/time.o time/gmtime.o \
    time/localtime.o time/strftime.o time/ctime_r.o time/clock_gettime.o time/clock_getres.o time/tzset.o
DIRENT_OBJ=dirent/alphasort.o dirent/opendir.o dirent/fdopendir.o dirent/readdir.o dirent/scandir.o dirent/closedir.o dirent/rewinddir.o
SIGNAL_OBJ=signal/signal.o signal/sa_signal_send.o signal/sa_signal_dispatch.o signal/sa_sigaction.o signal/sa_sigreturn.o signal/kill.o signal/sigsetops.o signal/strsignal.o signal/killpg.o
SETJMP_OBJ=setjmp/setjmp.o setjmp/siglongjmp.o
ASSERT_OBJ=assert/assert.o
UNISTD_OBJ=unistd/write.o unistd/close.o unistd/lseek.o unistd/read.o unistd/fork.o unistd/execvp.o unistd/dup2.o unistd/dup.o unistd/execv.o unistd/getpid.o unistd/chdir.o unistd/getcwd.o unistd/getopt.o unistd/getopt_long.o unistd/ftruncate.o unistd/msleep.o unistd/usleep.o unistd/pwrite.o unistd/pread.o unistd/recvfd.o unistd/sendfd.o unistd/channel.o unistd/sa_channel.o unistd/ipc_send.o unistd/sa_ipc_send.o unistd/ipc_recv.o unistd/sa_ipc_recv.o unistd/ipc_call.o unistd/sa_ipc_call.o unistd/sa_exec_mem.o unistd/exec_mem.o unistd/sa_close_all_except.o unistd/close_all_except.o unistd/exec_mem_sandboxed.o unistd/execv_sandboxed.o unistd/exec_fetch.o unistd/read_whole_file.o unistd/sa_exec_shm.o unistd/exec_mem_from_shm.o unistd/exec_mem_sandboxed_from_shm.o unistd/sync.o unistd/unlink.o unistd/rmdir.o unistd/process_set_name.o unistd/exec_image.o unistd/_exit.o unistd/access.o unistd/isatty.o unistd/pipe.o unistd/sleep.o unistd/getuid.o unistd/readlink.o unistd/gethostname.o unistd/getppid.o unistd/sysconf.o unistd/nanosleep.o unistd/link.o unistd/pause.o unistd/execve.o unistd/getentropy.o unistd/internal_od.o unistd/cloexec.o unistd/confstr.o unistd/setuid.o unistd/getlogin.o unistd/ttyname.o unistd/nice.o unistd/pgrp.o
MALLOC_OBJ=malloc/malloc.o
LIBGEN_OBJ=libgen/basename.o libgen/dirname.o
PTHREAD_OBJ=pthread/pthread_create.o pthread/pthread_join.o pthread/pthread_mutex_init.o pthread/pthread_mutex_lock.o pthread/pthread_mutex_trylock.o pthread/pthread_mutex_unlock.o pthread/pthread_self.o pthread/pthread_cond_timedwait.o pthread/pthread_cond_broadcast.o pthread/pthread_cond_signal.o pthread/pthread_equal.o pthread/pthread_mutex_timedlock.o pthread/abstime.o pthread/pthread_once.o pthread/pthread_key_create.o pthread/pthread_getspecific.o pthread/pthread_setspecific.o pthread/pthread_key_delete.o pthread/pthread_exit.o pthread/pthread_detach.o pthread/pthread_attr_init.o pthread/pthread_attr_destroy.o pthread/pthread_attr_setdetachstate.o pthread/pthread_attr_getdetachstate.o pthread/pthread_mutex_destroy.o pthread/pthread_mutexattr_init.o pthread/pthread_mutexattr_destroy.o pthread/pthread_mutexattr_settype.o pthread/pthread_mutexattr_gettype.o pthread/pthread_cond_init.o pthread/pthread_cond_destroy.o pthread/pthread_cond_wait.o pthread/pthread_kill.o pthread/pthread_live.o pthread/pthread_attr_setstacksize.o pthread/pthread_attr_getstacksize.o
SA_THREAD_OBJ=sa_thread/sa_thread_create.o sa_thread/sa_thread_self.o
POLL_OBJ=poll/poll.o
SOCKET_OBJ=sys/socket/net_call.o sys/socket/socket.o sys/socket/bind.o sys/socket/listen.o sys/socket/connect.o sys/socket/accept.o sys/socket/getsockname.o sys/socket/getpeername.o sys/socket/getsockopt.o sys/socket/setsockopt.o sys/socket/shutdown.o sys/socket/send.o sys/socket/recv.o sys/socket/sendto.o sys/socket/recvfrom.o
SCHED_OBJ=sched/sched_yield.o
TERMIOS_OBJ=termios/termios.o
PWD_OBJ=pwd/pwd.o grp/grp.o
NETDB_OBJ=netdb/freeaddrinfo.o netdb/getaddrinfo.o netdb/gai_strerror.o
ARPA_OBJ=arpa/inet/htons.o arpa/inet/ntohl.o arpa/inet/htonl.o arpa/inet/ntohs.o arpa/inet/inet_addr.o arpa/inet/inet_pton.o arpa/inet/inet_ntop.o
MATH_OBJ=musl/math/acosf.o musl/math/acoshf.o musl/math/acoshl.o musl/math/acosh.o musl/math/acosl.o \
    musl/math/acos.o musl/math/asinf.o musl/math/asinhf.o musl/math/asinhl.o musl/math/asinh.o \
    musl/math/asinl.o musl/math/asin.o musl/math/atan2f.o musl/math/atan2l.o musl/math/atan2.o \
    musl/math/atanf.o musl/math/atanhf.o musl/math/atanhl.o musl/math/atanh.o musl/math/atanl.o \
    musl/math/atan.o musl/math/cbrtf.o musl/math/cbrtl.o musl/math/cbrt.o musl/math/ceilf.o \
    musl/math/ceill.o musl/math/ceil.o musl/math/copysignf.o musl/math/copysignl.o \
    musl/math/copysign.o musl/math/__cosdf.o musl/math/cosf.o musl/math/coshf.o musl/math/coshl.o \
    musl/math/cosh.o musl/math/__cosl.o musl/math/cosl.o musl/math/__cos.o musl/math/cos.o \
    musl/math/erff.o musl/math/erfl.o musl/math/erf.o musl/math/exp10f.o musl/math/exp10l.o \
    musl/math/exp10.o musl/math/exp2f_data.o musl/math/exp2f.o musl/math/exp2l.o musl/math/exp2.o \
    musl/math/exp_data.o musl/math/expf.o musl/math/expl.o musl/math/expm1f.o musl/math/expm1l.o \
    musl/math/expm1.o musl/math/exp.o musl/math/__expo2f.o musl/math/__expo2.o musl/math/fabsf.o \
    musl/math/fabsl.o musl/math/fabs.o musl/math/fdimf.o musl/math/fdiml.o musl/math/fdim.o \
    musl/math/finitef.o musl/math/finite.o musl/math/floorf.o musl/math/floorl.o musl/math/floor.o \
    musl/math/fmaf.o musl/math/fmal.o musl/math/fma.o musl/math/fmaxf.o musl/math/fmaxl.o \
    musl/math/fmax.o musl/math/fminf.o musl/math/fminl.o musl/math/fmin.o musl/math/fmodf.o \
    musl/math/fmodl.o musl/math/fmod.o musl/math/__fpclassifyf.o musl/math/__fpclassifyl.o \
    musl/math/__fpclassify.o musl/math/frexpf.o musl/math/frexpl.o musl/math/frexp.o \
    musl/math/hypotf.o musl/math/hypotl.o musl/math/hypot.o musl/math/ilogbf.o musl/math/ilogbl.o \
    musl/math/ilogb.o musl/math/__invtrigl.o musl/math/j0f.o musl/math/j0.o musl/math/j1f.o \
    musl/math/j1.o musl/math/jnf.o musl/math/jn.o musl/math/ldexpf.o musl/math/ldexpl.o musl/math/ldexp.o \
    musl/math/lgammaf.o musl/math/lgammaf_r.o musl/math/lgammal.o musl/math/lgamma.o \
    musl/math/lgamma_r.o musl/math/llrintf.o musl/math/llrintl.o musl/math/llrint.o \
    musl/math/llroundf.o musl/math/llroundl.o musl/math/llround.o musl/math/log10f.o \
    musl/math/log10l.o musl/math/log10.o musl/math/log1pf.o musl/math/log1pl.o musl/math/log1p.o \
    musl/math/log2_data.o musl/math/log2f_data.o musl/math/log2f.o musl/math/log2l.o \
    musl/math/log2.o musl/math/logbf.o musl/math/logbl.o musl/math/logb.o musl/math/log_data.o \
    musl/math/logf_data.o musl/math/logf.o musl/math/logl.o musl/math/log.o musl/math/lrintf.o \
    musl/math/lrintl.o musl/math/lrint.o musl/math/lroundf.o musl/math/lroundl.o musl/math/lround.o \
    musl/math/__math_divzerof.o musl/math/__math_divzero.o musl/math/__math_invalidf.o \
    musl/math/__math_invalidl.o musl/math/__math_invalid.o musl/math/__math_oflowf.o \
    musl/math/__math_oflow.o musl/math/__math_uflowf.o musl/math/__math_uflow.o \
    musl/math/__math_xflowf.o musl/math/__math_xflow.o musl/math/modff.o musl/math/modfl.o \
    musl/math/modf.o musl/math/nanf.o musl/math/nanl.o musl/math/nan.o musl/math/nearbyintf.o \
    musl/math/nearbyintl.o musl/math/nearbyint.o musl/math/nextafterf.o musl/math/nextafterl.o \
    musl/math/nextafter.o musl/math/nexttowardf.o musl/math/nexttowardl.o \
    musl/math/nexttoward.o musl/math/__polevll.o musl/math/pow_data.o musl/math/powf_data.o \
    musl/math/powf.o musl/math/powl.o musl/math/pow.o musl/math/remainderf.o musl/math/remainderl.o \
    musl/math/remainder.o musl/math/__rem_pio2f.o musl/math/__rem_pio2_large.o \
    musl/math/__rem_pio2l.o musl/math/__rem_pio2.o musl/math/remquof.o musl/math/remquol.o \
    musl/math/remquo.o musl/math/rintf.o musl/math/rintl.o musl/math/rint.o musl/math/roundf.o \
    musl/math/roundl.o musl/math/round.o musl/math/scalbf.o musl/math/scalblnf.o \
    musl/math/scalblnl.o musl/math/scalbln.o musl/math/scalbnf.o musl/math/scalbnl.o \
    musl/math/scalbn.o musl/math/scalb.o musl/math/__signbitf.o musl/math/__signbitl.o \
    musl/math/__signbit.o musl/math/signgam.o musl/math/significandf.o musl/math/significand.o \
    musl/math/sincosf.o musl/math/sincosl.o musl/math/sincos.o musl/math/__sindf.o musl/math/sinf.o \
    musl/math/sinhf.o musl/math/sinhl.o musl/math/sinh.o musl/math/__sinl.o musl/math/sinl.o \
    musl/math/__sin.o musl/math/sin.o musl/math/sqrt_data.o musl/math/sqrtf.o musl/math/sqrtl.o \
    musl/math/sqrt.o musl/math/__tandf.o musl/math/tanf.o musl/math/tanhf.o musl/math/tanhl.o \
    musl/math/tanh.o musl/math/__tanl.o musl/math/tanl.o musl/math/__tan.o musl/math/tan.o \
    musl/math/tgammaf.o musl/math/tgammal.o musl/math/tgamma.o musl/math/truncf.o musl/math/truncl.o \
    musl/math/trunc.o
TB_OBJ=tb/sv.o tb/sb.o tb/sha1.o tb/ringbuffer.o
FUTEX_OBJ=futex/futex_wait.o futex/futex_wake.o
SYS_OBJ=sys/ioctl.o sys/select.o sys/time/gettimeofday.o sys/random/randomfill.o sys/mman/mmap.o sys/mman/munmap.o sys/mman/msync.o sys/times/times.o sys/stat/stat.o sys/stat/fstat.o sys/kpoll.o sys/waitod.o sys/wait.o sys/process_kill.o sys/stat/mkdir.o sys/stat/lstat.o sys/stat/fstatat.o sys/stat/umask.o sys/stat/chmod.o sys/stat/fchmod.o utime/utime.o locale/setlocale.o locale/nl_langinfo.o wchar/wcs.o wchar/mb.o wchar/wctype.o sys/irq/irq_ack.o sys/shm/shm_create.o sys/pci/pci.o sys/io_port/io_port_read.o sys/io_port/io_port_write.o sys/io_port/io_port_read_at.o sys/io_port/io_port_write_at.o sys/framebuffer/framebuffer_get_info.o sys/uptime/uptime_ms.o sys/uptime/uptime.o sys/tsc/tsc_mhz.o sys/usage/usage.o sys/utsname/uname.o sys/resource/resource.o sys/time/sa_adjtime.o

CTYPE_OBJ=ctype/isalnum.o ctype/isblank.o ctype/isgraph.o ctype/ispunct.o ctype/isxdigit.o ctype/isalpha.o ctype/iscntrl.o ctype/islower.o ctype/isspace.o ctype/tolower.o ctype/isascii.o  ctype/isdigit.o  ctype/isprint.o  ctype/isupper.o  ctype/toupper.o

OBJ=crti.o crt0.o crt1.o crtn.o systemcall.o setup.o tls.o ubsan.o mount_table.o path_resolve.o sandbox.o async_fs.o fs_buffer.o embedded_blob.o log.o $(STDIO_OBJ) $(STRING_OBJ) $(UNISTD_OBJ) $(ERRNO_OBJ) $(FCNTL_OBJ) $(ASSERT_OBJ) $(SIGNAL_OBJ) $(SETJMP_OBJ) $(MALLOC_OBJ) $(SYS_OBJ) $(MATH_OBJ) $(TB_OBJ) $(CTYPE_OBJ) $(STDLIB_OBJ) $(DIRENT_OBJ) $(TIME_OBJ) $(ARPA_OBJ) $(LIBGEN_OBJ) $(POLL_OBJ) $(SOCKET_OBJ) $(TERMIOS_OBJ) $(PWD_OBJ) $(PTHREAD_OBJ) $(SA_THREAD_OBJ) $(FUTEX_OBJ) $(SCHED_OBJ) $(NETDB_OBJ)
all: libc.a crt0.o

ifeq ($(IPC_CALL_SYSCALL),1)
unistd/sa_ipc_call.o: CFLAGS += -DIPC_CALL_SYSCALL
endif
unistd/sa_ipc_call.o: ../../meta/make_env

# The math sources are upstream musl, kept byte-identical for re-syncing,
# so the warnings that only object to its style are off for them alone.
$(MATH_OBJ): CFLAGS += -Wno-unused-parameter -Wno-unknown-pragmas -Wno-parentheses \
    -Wno-unused-but-set-variable -Wno-maybe-uninitialized
# musl's build supplies weak_alias and hidden from its internal features.h;
# the public headers must not, or every program gets a macro named hidden.
$(MATH_OBJ): CFLAGS += -include features.h -Imath

%.o: %.c
	$(CC) $(CFLAGS) -I. -o $@ -c $<

%.o: %.s
	$(AS) $< -o $@

libc.a: $(OBJ)
	$(AR) rcs libc.a $(OBJ)

install:
	mkdir -p ../../sysroot/usr/
	mkdir -p ../../sysroot/lib/
	# Removed first: cp -r only overwrites, so a deleted header would linger.
	rm -rf ../../sysroot/usr/include
	cp -r ../../include ../../sysroot/usr/
	cp -r include ../../sysroot/usr/
	cp -r musl/include ../../sysroot/usr/
	cp crt*.o ../../sysroot/lib/
	cp libc.a ../../sysroot/lib/
	# The math functions are in libc.a; -lm only has to find an archive.
	rm -f ../../sysroot/lib/libm.a
	$(AR) rcs ../../sysroot/lib/libm.a

clean:
	rm libc.a $(OBJ)
