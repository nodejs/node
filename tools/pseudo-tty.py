#!/usr/bin/env python3

import errno
import fcntl
import os
import pty
import select
import sys
import termios

STDIN = 0
STDOUT = 1
STDERR = 2

INPUT_AFTER_FLAG = '--input-after='
# Input is written to the terminal at most this much at a time. A non-blocking
# write that cannot go through all at once may be rejected (EAGAIN) instead of
# writing part of the data, which would explain large inputs never arriving on
# AIX. POSIX guarantees room for at least this much (_POSIX_MAX_INPUT), so each
# write fits once the child has read its input.
MAX_WRITE = 255


def read_output(fd):
  """Reads child output, returning None at EOF."""
  try:
    data = os.read(fd, 4096)
  except BlockingIOError:
    return b''
  except OSError as e:
    if e.errno != errno.EIO:
      raise
    return None  # EOF
  return data or None


def write_output(data):
  # Work around platform quirks. Some platforms echo ^D as \x04
  # (AIX, BSDs) and some don't (Linux).
  data = bytes(c for c in data if c >= b' '[0] or c in b'\t\n\r\f')
  while data:
    data = data[os.write(STDOUT, data):]


if __name__ == '__main__':
  argv = sys.argv[1:]

  # Optionally hold back the input until the child has printed a marker, so
  # that the input arrives while the child is running rather than before it
  # has set up the terminal.
  input_after = None
  if argv and argv[0].startswith(INPUT_AFTER_FLAG):
    input_after = argv.pop(0)[len(INPUT_AFTER_FLAG):].encode()

  parent_fd, child_fd = pty.openpty()
  assert parent_fd > STDIN

  mode = termios.tcgetattr(child_fd)
  # Don't translate \n to \r\n.
  mode[1] = mode[1] & ~termios.ONLCR  # oflag
  # Disable ECHOCTL. It's a BSD-ism that echoes e.g. \x04 as ^D but it
  # doesn't work on platforms like AIX and Linux. I checked Linux's tty
  # driver and it's a no-op, the driver is just oblivious to the flag.
  mode[3] = mode[3] & ~termios.ECHOCTL  # lflag
  termios.tcsetattr(child_fd, termios.TCSANOW, mode)

  pid = os.fork()
  if not pid:
    os.setsid()
    os.close(parent_fd)

    # Ensure the pty is a controlling tty.
    name = os.ttyname(child_fd)
    fd = os.open(name, os.O_RDWR)
    os.dup2(fd, child_fd)
    os.close(fd)

    os.dup2(child_fd, STDIN)
    os.dup2(child_fd, STDOUT)
    os.dup2(child_fd, STDERR)

    if child_fd > STDERR:
      os.close(child_fd)

    os.execve(argv[0], argv, os.environ)
    raise Exception('unreachable')

  os.close(child_fd)

  # Never block writing input to the child: the terminal echoes input into
  # the child's output, and a child that is waiting for its output to drain
  # (e.g. while changing terminal modes) would otherwise deadlock with us.
  flags = fcntl.fcntl(parent_fd, fcntl.F_GETFL)
  fcntl.fcntl(parent_fd, fcntl.F_SETFL, flags | os.O_NONBLOCK)

  pending = b''
  stdin_open = True
  ready = input_after is None
  seen = b''
  while True:
    rfds = [parent_fd] + ([STDIN] if stdin_open else [])
    wfds = [parent_fd] if ready and pending else []
    rfds, wfds, _ = select.select(rfds, wfds, [])

    if parent_fd in rfds:
      data = read_output(parent_fd)
      if data is None:
        break
      write_output(data)
      if not ready:
        seen = (seen + data)[-(len(input_after) + len(data)):]
        ready = input_after in seen

    if STDIN in rfds:
      data = os.read(STDIN, 4096)
      if data:
        pending += data
      else:
        stdin_open = False

    if parent_fd in wfds:
      try:
        pending = pending[os.write(parent_fd, pending[:MAX_WRITE]):]
      except BlockingIOError:
        pass
      except OSError as e:
        if e.errno != errno.EIO:
          raise
        pending = b''  # The child is gone.
