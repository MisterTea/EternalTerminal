#include "BinaryStdioConsole.hpp"
#include "Console.hpp"
#include "PollSet.hpp"
#include "PseudoTerminalConsole.hpp"
#include "RawSocketUtils.hpp"
#include "TestHeaders.hpp"
#include "TestSocketPair.hpp"
#ifndef WIN32
#include "UserSocketOps.hpp"
#endif

using namespace et;
using namespace et::test;

namespace {
// Exercises the default Console I/O on a socket, as FakeConsole does.
class SocketConsole : public Console {
 public:
  explicit SocketConsole(int _fd) : fd(_fd) {}
  std::optional<TerminalInfo> getTerminalInfo() override {
    return std::nullopt;
  }
  void setup() override {}
  void teardown() override {}
  int getFd() override { return fd; }

 private:
  int fd;
};
}  // namespace

TEST_CASE("Console reads socket input until the peer closes", "[Console]") {
  int sockets[2];
  REQUIRE(createTestSocketPair(sockets) == 0);
  REQUIRE(setSocketBlocking(sockets[0], false));
  SocketConsole console(sockets[0]);

  CHECK(console.getInputPollFds() == vector<int>{sockets[0]});
  CHECK(console.getOutputPollFd() == sockets[0]);

  string input;
  CHECK(console.readInput({}, &input) == ConsoleInputStatus::NONE);
  CHECK(input.empty());

  const string keys = "ls\r";
  REQUIRE(RawSocketUtils::writeSome(sockets[1], keys.data(), keys.size()) ==
          static_cast<ssize_t>(keys.size()));
  REQUIRE(waitOnSocketData(sockets[0], 1, 0));
  CHECK(console.readInput({sockets[0]}, &input) == ConsoleInputStatus::DATA);
  CHECK(input == keys);

  closeTestFd(sockets[1]);
  REQUIRE(waitOnSocketData(sockets[0], 1, 0));
  string eof;
  CHECK(console.readInput({sockets[0]}, &eof) == ConsoleInputStatus::CLOSED);
  CHECK(eof.empty());

  closeTestFd(sockets[0]);
}

TEST_CASE("Console writeSome delivers bytes to the fd", "[Console]") {
#ifdef WIN32
  SKIP("The default Windows Console writes to the process stdout handle");
#else
  int sockets[2];
  REQUIRE(createTestSocketPair(sockets) == 0);
  SocketConsole console(sockets[0]);

  CHECK(console.writeSome("") == 0);
  CHECK(console.writeSome("hello") == 5);
  console.write(" world");
  string received(11, '\0');
  RawSocketUtils::readAll(sockets[1], &received[0], received.size());
  CHECK(received == "hello world");

  closeTestFd(sockets[0]);
  closeTestFd(sockets[1]);
#endif
}

#ifndef WIN32
TEST_CASE("StdioConsole handles /dev/tty stdin without spinning", "[Console]") {
  int masterFd = -1;
  const pid_t pid = ::forkpty(&masterFd, nullptr, nullptr, nullptr);
  REQUIRE(pid >= 0);

  if (pid == 0) {
    const int savedStdout = ::dup(STDOUT_FILENO);
    if (savedStdout < 0) UserSocketOps::coverageExit(10);

    // Normal pty stdin and stdout poll both descriptors.
    {
      BinaryStdioConsole normal;
      normal.setup();
      if (normal.getInputPollFds() != vector<int>{STDOUT_FILENO, STDIN_FILENO})
        UserSocketOps::coverageExit(11);
    }

    // Redirect stdin to /dev/tty while keeping the pty on stdout.
    const int ttyFd = ::open("/dev/tty", O_RDONLY);
    if (ttyFd < 0 || ::dup2(ttyFd, STDIN_FILENO) < 0)
      UserSocketOps::coverageExit(12);
    if (ttyFd != STDIN_FILENO) ::close(ttyFd);

    PseudoTerminalConsole console;
    console.setup();
    const vector<int> pollFds = console.getInputPollFds();
#ifdef __APPLE__
    if (pollFds != vector<int>{STDOUT_FILENO}) UserSocketOps::coverageExit(13);
#else
    if (pollFds != vector<int>{STDOUT_FILENO, STDIN_FILENO})
      UserSocketOps::coverageExit(13);
#endif

    // Idle wait must sleep for the timeout rather than spinning.
    PollSet ps;
    for (int fd : pollFds) {
      ps.watch(fd, true, false);
    }
    const auto t0 = std::chrono::steady_clock::now();
    if (!ps.waitReadable(50).empty() ||
        std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(35)) {
      UserSocketOps::coverageExit(14);
    }

    // Keystrokes still arrive in raw mode through stdout.
    const char readyMarker = 'R';
    if (::write(STDOUT_FILENO, &readyMarker, 1) != 1)
      UserSocketOps::coverageExit(15);
    const set<int> ready = ps.waitReadable(1000);
    if (ready.empty()) UserSocketOps::coverageExit(16);
    string input;
    if (console.readInput(ready, &input) != ConsoleInputStatus::DATA ||
        input != "k") {
      UserSocketOps::coverageExit(17);
    }
    console.teardown();

    // Scope guard: non-tty stdout leaves stdin in the poll set.
    int pipeFds[2];
    if (::pipe(pipeFds) != 0 || ::dup2(pipeFds[1], STDOUT_FILENO) < 0)
      UserSocketOps::coverageExit(18);
    {
      BinaryStdioConsole pipedOut;
      pipedOut.setup();
      if (pipedOut.getInputPollFds() !=
          vector<int>{STDOUT_FILENO, STDIN_FILENO}) {
        UserSocketOps::coverageExit(19);
      }
    }
    ::close(pipeFds[0]);
    ::close(pipeFds[1]);

    // Scope guard: write-only tty stdout leaves stdin in the poll set.
    const char* slaveName = ::ttyname(savedStdout);
    if (!slaveName) UserSocketOps::coverageExit(20);
    const int wronlyTty = ::open(slaveName, O_WRONLY);
    if (wronlyTty < 0 || ::dup2(wronlyTty, STDOUT_FILENO) < 0)
      UserSocketOps::coverageExit(21);
    if (wronlyTty != STDOUT_FILENO) ::close(wronlyTty);
    {
      BinaryStdioConsole writeOnlyOut;
      writeOnlyOut.setup();
      if (writeOnlyOut.getInputPollFds() !=
          vector<int>{STDOUT_FILENO, STDIN_FILENO}) {
        UserSocketOps::coverageExit(22);
      }
    }

    // Scope guard: closed stdin is not a tty and stays in the poll set.
    if (::dup2(savedStdout, STDOUT_FILENO) < 0) UserSocketOps::coverageExit(23);
    ::close(STDIN_FILENO);
    {
      BinaryStdioConsole closedIn;
      closedIn.setup();
      if (closedIn.getInputPollFds() !=
          vector<int>{STDOUT_FILENO, STDIN_FILENO}) {
        UserSocketOps::coverageExit(24);
      }
    }
    ::close(savedStdout);
    UserSocketOps::coverageExit(0);
  }

  struct pollfd pfd = {masterFd, POLLIN, 0};
  if (::poll(&pfd, 1, 2000) > 0 && (pfd.revents & POLLIN) != 0) {
    char marker = 0;
    if (::read(masterFd, &marker, 1) == 1 && marker == 'R') {
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
      const char key = 'k';
      CHECK(::write(masterFd, &key, 1) == 1);
    }
  }
  int status = 0;
  REQUIRE(::waitpid(pid, &status, 0) == pid);
  ::close(masterFd);
  REQUIRE(WIFEXITED(status));
  CHECK(WEXITSTATUS(status) == 0);
}
#endif
