#include "Console.hpp"
#include "RawSocketUtils.hpp"
#include "StdioConsole.hpp"

namespace et {
namespace {
constexpr size_t kConsoleReadSize = 16 * 1024;

/**
 * @brief Reads @p readFd, using whether it is a tty to tell a user closing the
 * terminal (FAILED) from a pipe, file, or launcher-left descriptor running out
 * (CLOSED).
 *
 * The descriptor that was read must be the one judged: a heredoc on stdin
 * (`et -T host sh << EOF` in a terminal) hits EOF after its script while
 * stdout is still a tty, and must not end the session.
 */
ConsoleInputStatus readConsoleFd(int readFd, string* out) {
  char b[kConsoleReadSize];
  const ssize_t rc = ::read(readFd, b, sizeof(b));
  const int savedErrno = errno;
  if (rc > 0) {
    out->append(b, static_cast<size_t>(rc));
    return ConsoleInputStatus::DATA;
  }
  if (rc == 0) {
    if (isatty(readFd)) {
      LOG(INFO) << "Console EOF";
      return ConsoleInputStatus::FAILED;
    }
    LOG(INFO) << "Console is not a tty and is at EOF, disabling console input";
    return ConsoleInputStatus::CLOSED;
  }
  if (savedErrno == EAGAIN || savedErrno == EWOULDBLOCK ||
      savedErrno == EINTR) {
    return ConsoleInputStatus::NONE;
  }
  if (!isatty(readFd)) {
    LOG(INFO) << "Console is not a tty and cannot be read (" << savedErrno
              << "): " << strerror(savedErrno) << ", disabling console input";
    return ConsoleInputStatus::CLOSED;
  }
  LOG(INFO) << "Console read error: (" << savedErrno
            << "): " << strerror(savedErrno);
  return ConsoleInputStatus::FAILED;
}
}  // namespace

void Console::write(const string& s) {
  RawSocketUtils::writeAll(getFd(), s.data(), s.length());
}

size_t Console::writeSome(const string& s) {
  if (s.empty()) {
    return 0;
  }
  const ssize_t rc = ::write(getFd(), s.data(), s.size());
  if (rc < 0) {
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
      return 0;
    }
    throw std::runtime_error(string("console write failed: ") +
                             strerror(errno));
  }
  return static_cast<size_t>(rc);
}

ConsoleInputStatus Console::readInput(const set<int>& /*readyFds*/,
                                      string* out) {
  return readConsoleFd(getFd(), out);
}

void StdioConsole::setup() {
  setSocketBlocking(STDIN_FILENO, false);
  setSocketBlocking(STDOUT_FILENO, false);
  // macOS poll() returns POLLNVAL at once for an open /dev/tty
  // (`et host </dev/tty`), so the client loop would never sleep. Read
  // keystrokes from the terminal on stdout instead, as et 7.0 did.
  struct pollfd in = {STDIN_FILENO, POLLIN, 0};
  const int outFlags = fcntl(STDOUT_FILENO, F_GETFL, 0);
  pollStdin = !(::poll(&in, 1, 0) == 1 && (in.revents & POLLNVAL) != 0 &&
                isatty(STDIN_FILENO) && isatty(STDOUT_FILENO) &&
                outFlags >= 0 && (outFlags & O_ACCMODE) != O_WRONLY);
}

vector<int> StdioConsole::getInputPollFds() {
  // Keystrokes arrive on stdin. stdout is polled too because launchers such
  // as nohup(1) replace it with a regular file while leaving the tty on stdin;
  // reading that descriptor fails and disables input instead of spinning.
  if (!pollStdin) {
    return {STDOUT_FILENO};
  }
  return {STDOUT_FILENO, STDIN_FILENO};
}

int StdioConsole::getOutputPollFd() { return STDOUT_FILENO; }

ConsoleInputStatus StdioConsole::readInput(const set<int>& readyFds,
                                           string* out) {
  const int readFd =
      readyFds.count(STDIN_FILENO) != 0 ? STDIN_FILENO : STDOUT_FILENO;
  return readConsoleFd(readFd, out);
}
}  // namespace et
