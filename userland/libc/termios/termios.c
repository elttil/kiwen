// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <errno.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/termproto.h>
#include <termios.h>

static int require_terminal(int fd) {
  struct winsize ws;
  return ioctl(fd, TIOCGWINSZ, &ws);
}

static int get_mode(int fd, u32 *out_mode) {
  struct term_ctl req = {.op = TERM_CTL_GET_MODE};
  size_t len = 0;
  if (ERROR_SUCCESS != fs_control_once(fd, &req, sizeof(req), out_mode,
                                       sizeof(*out_mode), &len) ||
      len < sizeof(*out_mode)) {
    errno = ENOTTY;
    return -1;
  }
  return 0;
}

// The terminal has no line discipline: keys arrive as typed and unechoed,
// and output turns '\n' into CR LF. Only ISIG and ICANON change anything,
// and ICANON only makes VEOF end a read; the rest of a tcsetattr() is
// dropped, which POSIX allows, and callers that care read the result back.
int tcgetattr(int fd, struct termios *termios_p) {
  u32 mode;
  if (0 != get_mode(fd, &mode)) {
    return -1;
  }
  memset(termios_p, 0, sizeof(*termios_p));
  termios_p->c_lflag = ((mode & TERM_MODE_INTERRUPT) ? ISIG : 0) |
                       ((mode & TERM_MODE_EOF) ? ICANON : 0);
  termios_p->c_oflag = OPOST | ONLCR;
  termios_p->c_cflag = CS8 | CREAD | CLOCAL;
  termios_p->c_cc[VINTR] = 0x03;
  termios_p->c_cc[VQUIT] = 0x1C;
  termios_p->c_cc[VERASE] = '\b';
  termios_p->c_cc[VKILL] = 0x15;
  termios_p->c_cc[VEOF] = 0x04;
  termios_p->c_cc[VSTART] = 0x11;
  termios_p->c_cc[VSTOP] = 0x13;
  termios_p->c_cc[VSUSP] = 0x1A;
  termios_p->c_cc[VWERASE] = 0x17;
  termios_p->c_cc[VLNEXT] = 0x16;
  termios_p->c_cc[VMIN] = 1;
  termios_p->c_cc[VTIME] = 0;
  termios_p->c_ispeed = B38400;
  termios_p->c_ospeed = B38400;
  return 0;
}

int tcsetattr(int fd, int optional_actions, const struct termios *termios_p) {
  if (optional_actions < TCSANOW || optional_actions > TCSAFLUSH) {
    errno = EINVAL;
    return -1;
  }
  struct term_ctl req = {
      .op = TERM_CTL_SET_MODE,
      .a = ((termios_p->c_lflag & ISIG) ? TERM_MODE_INTERRUPT : 0) |
           ((termios_p->c_lflag & ICANON) ? TERM_MODE_EOF : 0)};
  size_t len = 0;
  if (ERROR_SUCCESS != fs_control_once(fd, &req, sizeof(req), NULL, 0, &len)) {
    errno = ENOTTY;
    return -1;
  }
  return 0;
}

// write() returns only once the terminal has taken the bytes.
int tcdrain(int fd) {
  return require_terminal(fd);
}

int tcflow(int fd, int action) {
  if (action < TCOOFF || action > TCION) {
    errno = EINVAL;
    return -1;
  }
  return require_terminal(fd);
}

int tcflush(int fd, int queue_selector) {
  if (queue_selector < TCIFLUSH || queue_selector > TCIOFLUSH) {
    errno = EINVAL;
    return -1;
  }
  return require_terminal(fd);
}

int tcsendbreak(int fd, int duration) {
  (void)duration;
  return require_terminal(fd);
}

speed_t cfgetispeed(const struct termios *termios_p) {
  return termios_p->c_ispeed;
}

speed_t cfgetospeed(const struct termios *termios_p) {
  return termios_p->c_ospeed;
}

int cfsetispeed(struct termios *termios_p, speed_t speed) {
  termios_p->c_ispeed = speed;
  return 0;
}

int cfsetospeed(struct termios *termios_p, speed_t speed) {
  termios_p->c_ospeed = speed;
  return 0;
}

void cfmakeraw(struct termios *termios_p) {
  termios_p->c_iflag &=
      ~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
  termios_p->c_oflag &= ~OPOST;
  termios_p->c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
  termios_p->c_cflag &= ~(CSIZE | PARENB);
  termios_p->c_cflag |= CS8;
  termios_p->c_cc[VMIN] = 1;
  termios_p->c_cc[VTIME] = 0;
}
