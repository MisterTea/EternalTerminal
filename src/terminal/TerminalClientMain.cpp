#include "TerminalClientMain.hpp"

#include <ctime>
#include <cxxopts.hpp>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <regex>

#include "BinaryStdioConsole.hpp"
#include "ClientArgParsing.hpp"
#include "ControlConsole.hpp"
#include "ControlListener.hpp"
#include "ControlPaths.hpp"
#include "DaemonCreator.hpp"
#include "Headers.hpp"
#include "HostParsing.hpp"
#include "MuxClient.hpp"
#include "MuxMaster.hpp"
#include "MuxProtocol.hpp"
#include "OpenSshLocalQueries.hpp"
#include "ParseConfigFile.hpp"
#include "PipeSocketHandler.hpp"
#include "PseudoTerminalConsole.hpp"
#include "SessionStore.hpp"
#include "SessionTombstone.hpp"
#include "SshSetupHandler.hpp"
#include "SubprocessUtils.hpp"
#include "TelemetryService.hpp"
#include "TerminalClient.hpp"
#include "TunnelUtils.hpp"
#include "WinsockContext.hpp"

namespace et {
namespace {
X11Forward prepareX11Forward(bool trusted, SubprocessUtils& subprocess) {
#ifdef WIN32
  throw runtime_error("X11 forwarding is unavailable on Windows clients");
#else
  const char* displayEnv = getenv("DISPLAY");
  if (!displayEnv || !*displayEnv) {
    throw runtime_error("X11 forwarding requires a local DISPLAY");
  }
  const string display = displayEnv;
  static const std::regex displayFormat(
      R"((\[[A-Za-z0-9_.:-]+\]|[A-Za-z0-9_.-]*):([0-9]{1,5})(?:\.([0-9]{1,5}))?)");
  std::smatch match;
  if (!std::regex_match(display, match, displayFormat)) {
    throw runtime_error("Unsupported local X11 DISPLAY format");
  }
  const int number = std::stoi(match[2].str());
  X11Forward forward;
  forward.screen = match[3].matched ? std::stoi(match[3].str()) : 0;
  if (number > 59535 || forward.screen > 65535) {
    throw runtime_error("Invalid local X11 DISPLAY number or screen");
  }
  const string host = match[1].str();
  if (host.empty() || host == "unix") {
    forward.endpoint.set_name("/tmp/.X11-unix/X" + std::to_string(number));
  } else {
    forward.endpoint.set_name(
        host.front() == '[' ? host.substr(1, host.size() - 2) : host);
    forward.endpoint.set_port(6000 + number);
  }
  vector<string> args;
  struct TempAuthority {
    string directory;
    ~TempAuthority() {
      if (!directory.empty()) {
        std::error_code error;
        std::filesystem::remove_all(directory, error);
      }
    }
  } authority;
  if (!trusted) {
    string pattern = GetTempDirectory() + "et_xauth_XXXXXX";
    if (!mkdtemp(pattern.data())) {
      throw runtime_error("Could not create a local X11 authority directory");
    }
    authority.directory = std::move(pattern);
    const string path = authority.directory + "/authority";
    if (!std::ofstream(path)) {
      throw runtime_error("Could not create a local X11 authority file");
    }
    // Give the local X server slightly longer than ET's admission window.
    forward.expires = std::chrono::steady_clock::now() + X11UntrustedTimeout;
    subprocess.SubprocessToStringInteractive(
        "xauth",
        {"-f", path, "generate", display, ".", "untrusted", "timeout", "1260"});
    args = {"-f", path};
  }
  args.insert(args.end(), {"list", display});
  std::istringstream cookies(
      subprocess.SubprocessToStringInteractive("xauth", args));
  string line;
  while (std::getline(cookies, line)) {
    std::istringstream record(line);
    string address, protocol, hexCookie, extra;
    if (!(record >> address >> protocol >> hexCookie) || (record >> extra) ||
        protocol != X11AuthProtocol || hexCookie.size() != X11CookieSize * 2) {
      continue;
    }
    string cookie(X11CookieSize, '\0');
    size_t decoded = 0;
    if (sodium_hex2bin(reinterpret_cast<unsigned char*>(cookie.data()),
                       cookie.size(), hexCookie.data(), hexCookie.size(),
                       nullptr, &decoded, nullptr) == 0 &&
        decoded == X11CookieSize) {
      forward.localCookie = std::move(cookie);
      break;
    }
  }
  if (forward.localCookie.empty()) {
    throw runtime_error(
        trusted ? "xauth found no local X11 cookie"
                : "xauth could not generate an untrusted X11 cookie");
  }
  forward.destination =
      string(X11ForwardPrefix) + genRandomAlphaNum(X11ForwardTokenSize);
  forward.proxyCookie.resize(X11CookieSize);
  randombytes_buf(forward.proxyCookie.data(), forward.proxyCookie.size());
  return forward;
#endif
}

// A short random suffix for an unnamed --ctl session's socket name.
string genRandomHandle() {
  static const char* kHex = "0123456789abcdef";
  std::random_device rd;
  string handle;
  for (int i = 0; i < 6; i++) {
    handle.push_back(kHex[rd() % 16]);
  }
  return handle;
}

bool ping(SocketEndpoint socketEndpoint,
          shared_ptr<SocketHandler> clientSocketHandler) {
  VLOG(1) << "Connecting";
  int socketFd = clientSocketHandler->connect(socketEndpoint);
  if (socketFd == -1) {
    VLOG(1) << "Could not connect to host";
    return false;
  }
  clientSocketHandler->close(socketFd);
  return true;
}

// The reason keeps OpenSSH's wording (e.g. "Operation timed out"): VS Code
// Remote-SSH retries on those phrases but gives up on anything else.
void reportUnreachable(const SocketEndpoint& endpoint,
                       const shared_ptr<SocketHandler>& socketHandler) {
  const string reason = socketHandler->getLastConnectError();
  CLOG(INFO, "stderr") << "Could not reach the ET server: " << endpoint.name()
                       << ":" << endpoint.port()
                       << (reason.empty() ? "" : ": " + reason) << endl;
}

void handleParseException(std::exception& e, cxxopts::Options& options) {
  CLOG(INFO, "stderr") << "Exception: " << e.what() << "\n" << endl;
  CLOG(INFO, "stderr") << options.help({}) << endl;
}

template <class T, class DefaultT>
T extractSingleOptionWithDefault(const cxxopts::ParseResult& result,
                                 const cxxopts::Options& options,
                                 const string& name, DefaultT defaultValue) {
  auto count = result.count(name);
  if (count == 0) {
    return defaultValue;
  }
  if (count == 1) {
    return result[name].as<T>();
  }
  throw cxxopts::exceptions::exception("Value for " + name +
                                       " must be specified only once");
}

enum class AttachResult { ATTACHED, INVALID_SESSION, FAILED };
enum class KillResult { KILLED, INVALID_SESSION, FAILED };

bool deleteSavedSession(const string& name) {
  try {
    deleteSession(name);
    return true;
  } catch (const std::exception& e) {
    CLOG(INFO, "stderr") << "Warning: Could not delete saved session '" << name
                         << "': " << e.what() << endl;
    return false;
  }
}

string displayTitle(const string& title) {
  if (title.empty()) {
    return "-";
  }
  if (title.size() <= 32) {
    return title;
  }
  // Leave room for the 3-byte ellipsis without splitting a UTF-8 sequence.
  size_t keep = 29;
  while (keep > 0 && (static_cast<unsigned char>(title[keep]) & 0xc0) == 0x80) {
    --keep;
  }
  return title.substr(0, keep) + "…";
}

void printSessionCandidate(const SessionInfo& session) {
  CLOG(INFO, "stderr") << "  " << session.name << " ["
                       << displayTitle(session.title) << "] (" << session.host
                       << ":" << session.port << ")" << endl;
}

bool sessionNameIsOccupied(const string& name) {
  try {
    const fs::path path = sessionDirPath() + "/" + name;
    std::error_code ec;
    const fs::file_status status = fs::symlink_status(path, ec);
    if (ec) {
      return ec.value() != ENOENT;
    }
    return status.type() != fs::file_type::not_found;
  } catch (...) {
    return true;
  }
}

string makeDefaultSessionName() {
  char date[16];
  const time_t now = time(NULL);
  struct tm localTm;
  localtime_r(&now, &localTm);
  strftime(date, sizeof(date), "%Y%m%d", &localTm);

  const string base = string(date) + "-";
  string lastCandidate;
  for (int attempt = 0; attempt < 16; ++attempt) {
    const string candidate = base + genRandomAlphaNum(4);
    lastCandidate = candidate;
    if (!sessionNameIsOccupied(candidate)) {
      return candidate;
    }
  }

  // The no-clobber save will fail on an occupied name.
  return lastCandidate;
}

optional<SessionInfo> resolveSavedSession(const string& query) {
  const vector<SessionInfo> savedSessions = listSessions();
  for (const auto& candidate : savedSessions) {
    if (candidate.name == query) {
      return candidate;
    }
  }

  if (!query.empty()) {
    const string lowercaseQuery = lowercaseAscii(query);
    vector<SessionInfo> matches;
    for (const auto& candidate : savedSessions) {
      if (lowercaseAscii(candidate.name).find(lowercaseQuery) != string::npos ||
          lowercaseAscii(candidate.title).find(lowercaseQuery) !=
              string::npos) {
        matches.push_back(candidate);
      }
    }
    if (matches.size() == 1) {
      return matches.front();
    }
    if (matches.size() > 1) {
      CLOG(INFO, "stderr") << "Multiple saved sessions match '" << query
                           << "':" << endl;
      for (const auto& candidate : matches) {
        printSessionCandidate(candidate);
      }
      return nullopt;
    }
  }

  CLOG(INFO, "stderr") << "No saved session named '" << query << "'" << endl;
  for (const auto& candidate : savedSessions) {
    printSessionCandidate(candidate);
  }
  return nullopt;
}

/*
 * Serve a control session: detach, answer etctl on the control socket for as
 * long as the session lives, and leave a note behind saying why it stopped.
 *
 * Both ways of arriving at a live session -- bootstrapping a new one over SSH
 * and reattaching to one already running -- end up here, so a control session
 * behaves the same either way.
 */
#ifndef WIN32
int runControlSession(TerminalClient& client,
                      shared_ptr<ControlConsole> controlConsole,
                      const string& ctlName, const string& socketPath,
                      const string& command, const string& hostLabel) {
  // Double-fork into the background; the parent exits here.
  DaemonCreator::create(true, "");

  ControlListener listener(
      controlConsole, socketPath, [&client]() { client.shutdown(); },
      [&client]() { return client.isConnected(); }, hostLabel);
  listener.start();
  // A control session is always persistent, so honor --command as a one-shot
  // startup command run on connect (e.g. to set up a clean-room shell) instead
  // of silently dropping it.  noexit is implied, so run() injects
  // "<command>\n" and does not append "; exit".  An adopted session already
  // ran it when it was created, and its shell may have something in the
  // foreground now, so it is not replayed.
  const bool adopted = client.attachedToExisting();
  const int status = client.run(adopted ? "" : command, /*noexit=*/true);
  // run() returning is what ends a control session, and unlinking the socket
  // is all the next `etctl` command would otherwise see. Leave the reason
  // behind first, so that command can say what happened instead of reporting
  // a missing file.
  const string endedBecause = client.exitReason();
  LOG(INFO) << "Control session '" << ctlName << "' ending: " << endedBecause;
  session_tombstone::write(ctlName, endedBecause);
  listener.shutdown();
  return status;
}
#endif

AttachResult attachSavedSession(
    const string& name, const SessionInfo& session, const string& command,
    bool noexit, bool noTerminal, int keepaliveDuration,
    shared_ptr<Console> consoleOverride = nullptr,
    const std::function<void(TerminalClient&)>& drive = nullptr,
    const std::function<void(TerminalClient&)>& onReady = nullptr) {
  SocketEndpoint endpoint;
  endpoint.set_name(session.host);
  endpoint.set_port(session.port);
  shared_ptr<SocketHandler> socket(new TcpSocketHandler());
  shared_ptr<SocketHandler> pipeSocket(new PipeSocketHandler());

  if (!ping(endpoint, socket)) {
    reportUnreachable(endpoint, socket);
    return AttachResult::FAILED;
  }

  shared_ptr<Console> console = consoleOverride;
  if (!console && !noTerminal) {
    console.reset(new PseudoTerminalConsole());
  }
  bool sessionEnded = false;
  try {
    TerminalClient client(
        socket, pipeSocket, endpoint, session.id, session.passkey, console,
        /*jumphost=*/false, /*tunnels=*/"", /*reverseTunnels=*/"",
        /*forwardSshAgent=*/false, /*identityAgent=*/"", keepaliveDuration,
        /*envVars=*/{}, /*noPty=*/false, /*command=*/"",
        /*dynamicForwards=*/{}, /*stdioForward=*/"",
        /*maxConnectAttempts=*/15,
        /*resumeSavedSession=*/true, [name]() { return touchSession(name); },
        [name](const string& title) {
          return updateSessionTitle(name, title);
        });
    if (onReady) {
      onReady(client);
    }
    if (drive) {
      drive(client);
    } else {
      client.run(command, noexit);
    }
    sessionEnded = client.sessionEndedByServer();
  } catch (const runtime_error& err) {
    if (string(err.what()) == TerminalClient::INVALID_SESSION_CONNECT_ERROR) {
      return AttachResult::INVALID_SESSION;
    }
    CLOG(INFO, "stderr") << "Could not attach to session '" << name
                         << "': " << err.what() << endl;
    return AttachResult::FAILED;
  }

  if (sessionEnded) {
    deleteSavedSession(name);
  }
  return AttachResult::ATTACHED;
}

KillResult killSavedSession(const SessionInfo& session) {
  SocketEndpoint endpoint;
  endpoint.set_name(session.host);
  endpoint.set_port(session.port);
  shared_ptr<SocketHandler> socket(new TcpSocketHandler());
  shared_ptr<SocketHandler> pipeSocket(new PipeSocketHandler());

  if (!ping(endpoint, socket)) {
    reportUnreachable(endpoint, socket);
    return KillResult::FAILED;
  }

  try {
    TerminalClient client(
        socket, pipeSocket, endpoint, session.id, session.passkey,
        /*console=*/nullptr, /*jumphost=*/false, /*tunnels=*/"",
        /*reverseTunnels=*/"", /*forwardSshAgent=*/false,
        /*identityAgent=*/"", MAX_CLIENT_KEEP_ALIVE_DURATION,
        /*envVars=*/{}, /*noPty=*/false, /*command=*/"",
        /*dynamicForwards=*/{}, /*stdioForward=*/"",
        /*maxConnectAttempts=*/3,
        /*resumeSavedSession=*/true);
    if (!client.killSession(15)) {
      CLOG(INFO, "stderr")
          << "The server did not confirm termination of session '"
          << session.name << "'" << endl;
      return KillResult::FAILED;
    }
  } catch (const runtime_error& err) {
    if (string(err.what()) == TerminalClient::INVALID_SESSION_CONNECT_ERROR) {
      return KillResult::INVALID_SESSION;
    }
    CLOG(INFO, "stderr") << "Could not kill session '" << session.name
                         << "': " << err.what() << endl;
    return KillResult::FAILED;
  }
  return KillResult::KILLED;
}

// Resolved SSH config information for a host
struct ResolvedSshConfig {
  string hostname;  // Resolved HostName (or original if not an alias)
  string username;  // Username from SSH config (empty if not specified)
};

// Parse the selected SSH policy. An empty path preserves ET's legacy ambient
// behavior, "none" disables parsing, and every other value names the sole
// configuration file to read.
void parseSelectedSshConfig(const string& host, Options* options,
                            const string& sshConfigPath) {
  if (sshConfigPath == "none") {
    return;
  }
  // User before system configuration, whose values only fill the gaps.
  vector<string> files;
  if (!sshConfigPath.empty()) {
    files.push_back(sshConfigPath);
  } else {
    char* homeDir = ssh_get_user_home_dir();
    if (homeDir != NULL) {
      files.push_back(string(homeDir) + USER_SSH_CONFIG_PATH);
      free(homeDir);
    }
    files.push_back(SYSTEM_SSH_CONFIG_PATH);
  }
  parse_ssh_config_files(host.c_str(), options, files);
}

// Resolve a host alias via SSH config lookup
ResolvedSshConfig resolveSshConfigHost(const string& hostAlias,
                                       const string& sshConfigPath) {
  ResolvedSshConfig result;
  result.hostname = hostAlias;  // Default to original if not resolved

  Options opts = {NULL, NULL, NULL, NULL, NULL, NULL, 0,    0, 0,
                  0,    0,    NULL, NULL, 0,    0,    NULL, {}};

  ssh_options_set(&opts, SSH_OPTIONS_HOST, hostAlias.c_str());
  parseSelectedSshConfig(hostAlias, &opts, sshConfigPath);

  if (opts.host) {
    result.hostname = string(opts.host);
  }
  if (opts.username) {
    result.username = string(opts.username);
  }

  freeOptionsFields(&opts);
  return result;
}

// Releases process-wide client state on every return from
// TerminalClientMain(), including early usage errors.
class ClientMainCleanup {
 public:
  ClientMainCleanup(WinsockContext* context, Options* sshConfigOptions)
      : context_(context), sshConfigOptions_(sshConfigOptions) {}

  ~ClientMainCleanup() {
    freeOptionsFields(sshConfigOptions_);
    context_->release();
    if (TelemetryService::exists()) {
      TelemetryService::get()->shutdown();
      TelemetryService::destroy();
    }
    el::Helpers::uninstallPreRollOutCallback();
  }

 private:
  WinsockContext* context_;
  Options* sshConfigOptions_;
};
}  // namespace

int TerminalClientMain(int argc, char** argv,
                       const TerminalClientMainHooks& hooks) {
  WinsockContext context;
  string tmpDir = GetTempDirectory();

  // Setup easylogging configurations
  el::Configurations defaultConf = LogHandler::setupLogHandler(&argc, &argv);
  LogHandler::setupConsoleLoggers();

  et::HandleTerminate();

  // Empty when the session is not saved.
  string sessionName = "";
  bool sessionEndedByServer = false;

  // Override easylogging handler for sigint. Both handlers exit() so atexit
  // cleanup (e.g. the temporary ssh-agent proxy) runs.
  ::signal(SIGINT, et::InterruptSignalHandler);
  ::signal(SIGTERM, et::TerminateSignalHandler);

  Options sshConfigOptions = {
      NULL,  // username
      NULL,  // host
      NULL,  // sshdir
      NULL,  // knownhosts
      NULL,  // ProxyCommand
      NULL,  // ProxyJump
      0,     // timeout
      0,     // port
      0,     // StrictHostKeyChecking
      0,     // ssh2
      0,     // ssh1
      NULL,  // gss_server_identity
      NULL,  // gss_client_identity
      0,     // gss_delegate_creds
      0,     // forward_agent
      NULL,  // identity_agent
      {}     // local_forwards (empty vector)
  };
  ClientMainCleanup cleanup(&context, &sshConfigOptions);

  // Parse OpenSSH mux Control* options before cxxopts. --ssh-option remains
  // the bootstrap-ssh escape hatch and is not reused for session mux.
  MuxParseResult muxParse;
  try {
    muxParse = parseMuxCliOptions(argc, argv);
  } catch (const std::exception& ex) {
    CLOG(INFO, "stderr") << "Exception: " << ex.what() << endl;
    return 1;
  }
  MuxOptions muxOptions = muxParse.options;
  vector<string> argvStorage = muxParse.remainingArgs;
  vector<char*> argvPointers;
  argvPointers.reserve(argvStorage.size() + 1);
  for (auto& s : argvStorage) {
    argvPointers.push_back(&s[0]);
  }
  argvPointers.push_back(nullptr);
  argc = static_cast<int>(argvStorage.size());
  argv = argvPointers.data();

  // Parse command line arguments
  cxxopts::Options options("et", "Remote shell for the busy and impatient");
  int exitCode = 0;
  try {
    options.allow_unrecognised_options();
    options.positional_help("");
    options.custom_help(
        "[OPTION...] [user@]host[:port] [command...]\n\n"
        "  Note that 'host' can be a hostname or ipv4 address with or without "
        "a port\n  or an ipv6 address. If the ipv6 address is abbreviated with "
        ":: then it must\n  be specified without a port (use --port).\n"
        "  A positional command after the host is equivalent to --command "
        "(ssh-style).\n"
        "  -p is the sshd port, not the etserver port. -L/-R/-D/-W are "
        "OpenSSH forwards.\n"
        "  -t requests a pty; --tunnel is the ET forward syntax.\n\n"
        "  OpenSSH mux: -M / -o ControlMaster=yes|auto|no, "
        "-S / -o ControlPath=PATH, -o ControlPersist=yes|<seconds>|no, "
        "-O check|exit|stop|forward|cancel.");

    options.add_options()             //
        ("h,help", "Print help")      //
        ("version", "Print version")  //
        ("V",
         "Print an OpenSSH-compatible version line and exit")  //
        ("G",
         "Print resolved OpenSSH-style configuration for the destination and "
         "exit without connecting")  //
        ("u,username", "Username",
         cxxopts::value<std::string>())  //
        ("host", "Remote host name",
         cxxopts::value<std::string>())  //
        ("port", "Remote machine etserver port",
         cxxopts::value<int>()->default_value("2022"))  //
        ("command", "Run command on connect and exit after command is run",
         cxxopts::value<std::string>())  //
        ("noexit",
         "Used together with --command to not exit after command is run")  //
        ("terminal-path",
         "Path to etterminal on server side. "
         "Use if etterminal is not on the system path.",
         cxxopts::value<std::string>())  //
        ("tunnel",
         "Tunnel: Array of source:destination ports or "
         "srcStart-srcEnd:dstStart-dstEnd (inclusive) port ranges (e.g. "
         "10080:80,10443:443, 10090-10092:8000-8002), ssh-style -L/-R "
         "argument, or Unix socket paths (e.g. "
         "/tmp/local.sock:/tmp/remote.sock, 8080:/tmp/remote.sock, "
         "/tmp/local.sock:8080). Defaults to localhost for bind address "
         "unless ssh-style tunnel argument is used.",
         cxxopts::value<std::string>())  //
        ("r,reversetunnel",
         "Reverse Tunnel: Same syntax as --tunnel but reversed. "
         "-R is the OpenSSH form.",
         cxxopts::value<std::string>())  //
        ("j,jumphost", "jumphost between localhost and destination",
         cxxopts::value<std::string>())  //
        ("jport", "Jumphost machine port",
         cxxopts::value<int>()->default_value("2022"))  //
        ("jserverfifo",
         "If set, communicate to jumphost on the matching fifo name",
         cxxopts::value<string>()->default_value(""))  //
        ("kill-other-sessions",
         "kill all old sessions belonging to the user")  //
        ("close-on-hangup",
         "terminate the remote session when this terminal receives SIGHUP or "
         "closes")  //
        ("disconnect-timeout",
         "Minutes a disconnected etterminal may stay alive before etserver "
         "closes it for this session. 0 means no timeout. Overrides the "
         "etserver global when set.",
         cxxopts::value<int>())  //
        ("macserver",
         "Set when connecting to an macOS server.  Sets "
         "--terminal-path=/usr/local/bin/etterminal")  //
        ("verbose", "Log verbosity. Overrides repeatable -v when both are set.",
         cxxopts::value<int>())  //
        ("k,keepalive", "Client keepalive duration in seconds",
         cxxopts::value<int>())  //
        ("logdir", "Base directory for log files.",
         cxxopts::value<std::string>()->default_value(tmpDir))  //
        ("logtostdout", "Write log to stdout")                  //
        ("silent", "Disable logging")                           //
        ("no-terminal",
         "Do not create a local terminal. The remote shell still starts. "
         "-N is the OpenSSH form and runs no remote command.")  //
        ("D,dynamic",
         "Dynamic application-level port forwarding: listen on "
         "[bind_address:]port and accept SOCKS4/SOCKS5 connections that "
         "choose a remote TCP or Unix destination after connect (ssh -D). "
         "May be specified multiple times.",
         cxxopts::value<std::vector<std::string>>())  //
        ("W,stdio-forward",
         "Forward client stdio to host:port (or a Unix socket path) over the "
         "secure channel without a remote shell (ssh -W). Implies no local "
         "terminal.",
         cxxopts::value<std::string>())  //
        ("T,no-pty",
         "Run the remote command on pipes instead of a pty (binary stdio, "
         "separate stderr, no shell injection). -t requests a pty and wins "
         "when it appears later.")  //
        ("ctl",
         "Run as a background control session driven by etctl (no local "
         "terminal); name it with --name, relocate its socket with "
         "--ctl-socket. With --command, that command runs once on "
         "connect and the session stays alive.")  //
        ("ctl-socket",
         "Path for the --ctl socket (default ~/.et/control/<name>.sock)",
         cxxopts::value<std::string>())                    //
        ("forward-ssh-agent", "Forward ssh-agent socket")  //
        ("ssh-socket", "The ssh-agent socket to forward",
         cxxopts::value<std::string>())  //
        ("F,ssh-config",
         "Read only this absolute SSH configuration file (or 'none')",
         cxxopts::value<std::string>())  //
        ("no-ssh-config",
         "Do not read user or system SSH configuration for the destination "
         "or jumphost")  //
        ("telemetry",
         "Allow et to anonymously send errors to guide future improvements",
         cxxopts::value<bool>()->default_value("true"))  //
        ("name", "Name this session so it can be reattached later",
         cxxopts::value<std::string>())                             //
        ("no-persist", "Do not save credentials for this session")  //
        ("attach", "Reattach by session name or unique title substring",
         cxxopts::value<std::string>())  //
        ("kill", "End a saved session by name or unique title substring",
         cxxopts::value<std::string>())           //
        ("list", "List saved sessions and exit")  //
        ("serverfifo",
         "If set, communicate to etserver on the matching fifo name",
         cxxopts::value<std::string>()->default_value(""))  //
        ("ssh-option", "Options to pass down to `ssh -o`",
         cxxopts::value<std::vector<std::string>>())  //
        ("o",
         "OpenSSH-style session option applied to the resolved config "
         "(e.g. -o ConnectTimeout=10). Distinct from --ssh-option.",
         cxxopts::value<std::vector<std::string>>())  //
        // These letters are removed by the short-flag pre-pass. They are
        // registered so --help lists the OpenSSH meanings.
        ("p", "sshd port. Does not change the etserver port (--port).",
         cxxopts::value<int>())                                  //
        ("l", "Remote username", cxxopts::value<std::string>())  //
        ("c", "Cipher spec passed to the bootstrap ssh",
         cxxopts::value<std::string>())                  //
        ("t", "Request a pty. Does not open a tunnel.")  //
        ("X", "Enable untrusted X11 forwarding.")        //
        ("Y", "Enable trusted X11 forwarding.")          //
        ("x", "Disable X11 forwarding.")                 //
        ("f",
         "Background after the session is up. Does not forward ssh-agent.")  //
        ("N", "Do not run a remote command (forwards only)")                 //
        ("v",
         "Increase log verbosity. Repeatable. --verbose=N overrides it.")  //
        ("e", "Escape character. Accepted and not applied.",
         cxxopts::value<std::string>())  //
        ("L", "Local port forward (OpenSSH -L). Repeatable.",
         cxxopts::value<std::vector<std::string>>())  //
        ("R", "Remote port forward (OpenSSH -R). Repeatable.",
         cxxopts::value<std::vector<std::string>>())  //
        ("i", "Identity file passed to the bootstrap ssh. Repeatable.",
         cxxopts::value<std::vector<std::string>>())  //
        ("J", "Jump host. Same as --jumphost; the later flag wins.",
         cxxopts::value<std::string>());

    options.parse_positional({"host"});
    vector<string> rawArgs;
    rawArgs.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) {
      rawArgs.emplace_back(argv[i]);
    }
    EtArgvSplit argvSplit = splitEtArgvAtHost(rawArgs);
    vector<char*> clientArgv;
    clientArgv.reserve(argvSplit.clientArgs.size());
    for (auto& arg : argvSplit.clientArgs) {
      clientArgv.push_back(&arg[0]);
    }
    auto result =
        options.parse(static_cast<int>(clientArgv.size()), clientArgv.data());
    TerminalClient::configureCloseOnHangup(result.count("close-on-hangup"));
    if (result.count("close-on-hangup")) {
#ifdef WIN32
      SetConsoleCtrlHandler(TerminalClient::consoleCtrlHandler, TRUE);
#else
      ::signal(SIGHUP, TerminalClient::requestHangupClose);
#endif
    }

    if (result.count("help")) {
      CLOG(INFO, "stdout") << options.help({}) << endl;
      return 0;
    }

    if (result.count("version")) {
      CLOG(INFO, "stdout") << "et version " << ET_VERSION << endl;
      return 0;
    }

    // -O control commands talk only to an existing master socket.
    if (!muxOptions.ctlCommand.empty()) {
      if (muxOptions.controlPath.empty()) {
        CLOG(INFO, "stderr")
            << "-O requires ControlPath (-S or -o ControlPath=...)" << endl;
        return 1;
      }
      MuxClient ctl(muxOptions.controlPath);
      if (muxOptions.ctlCommand == "forward" ||
          muxOptions.ctlCommand == "cancel") {
        if (!ctl.connect()) {
          CLOG(INFO, "stderr")
              << "Control socket connect failed: " << muxOptions.controlPath
              << endl;
          return 1;
        }
        string tunnel_arg =
            mergeForwardSpecs(extractSingleOptionWithDefault<string>(
                                  result, options, "tunnel", ""),
                              muxParse.ssh.localForwards);
        if (tunnel_arg.empty()) {
          CLOG(INFO, "stderr") << "-O " << muxOptions.ctlCommand
                               << " requires -L or --tunnel" << endl;
          return 1;
        }
        auto requests = parseRangesToRequests(tunnel_arg);
        int rc = 0;
        for (const auto& pfsr : requests) {
          MuxOpenForwardRequest fwd = muxForwardFromTunnel(pfsr);
          string error;
          bool ok = muxOptions.ctlCommand == "forward"
                        ? ctl.openForward(fwd, &error)
                        : ctl.closeForward(fwd, &error);
          if (!ok) {
            CLOG(INFO, "stderr") << error << endl;
            rc = 1;
          }
        }
        return rc;
      }
      return ctl.runCtlCommand(muxOptions.ctlCommand);
    }

    // Attach to an existing ControlMaster instead of opening a new session.
    if (shouldAttachToMuxMaster(muxOptions)) {
      if (muxParse.ssh.forwardX11) {
        throw runtime_error("X11 forwarding requires a new ET session");
      }
      MuxClient passenger(muxOptions.controlPath);
      if (!passenger.connect()) {
        CLOG(INFO, "stderr") << "Failed to attach to ControlPath "
                             << muxOptions.controlPath << endl;
        return 1;
      }
      string tunnel_arg = mergeForwardSpecs(
          extractSingleOptionWithDefault<string>(result, options, "tunnel", ""),
          muxParse.ssh.localForwards);
      if (!tunnel_arg.empty()) {
        auto requests = parseRangesToRequests(tunnel_arg);
        for (const auto& pfsr : requests) {
          MuxOpenForwardRequest fwd = muxForwardFromTunnel(pfsr);
          string error;
          if (!passenger.openForward(fwd, &error)) {
            CLOG(INFO, "stderr")
                << "Mux open forward failed: " << error << endl;
            return 1;
          }
        }
      }
      string command = resolveRemoteCommand(
          argvSplit.commandOperands, result.count("command") > 0,
          result.count("command") ? result["command"].as<string>() : "");
      if (remoteCommandConflictsWithNoCommand(muxParse.ssh.noRemoteCommand,
                                              command)) {
        CLOG(INFO, "stderr")
            << "-N cannot be combined with a remote command" << endl;
        return 1;
      }
      const bool wantTty = muxParse.ssh.pty != PtyOverride::Disable &&
                           !muxParse.ssh.noRemoteCommand;
#ifndef WIN32
      uint32_t sessionId = 0;
      uint32_t exitStatus = 255;
      string error;
      if (!passenger.newSession(command, wantTty, STDIN_FILENO, STDOUT_FILENO,
                                STDERR_FILENO, &sessionId, &error,
                                &exitStatus)) {
        CLOG(INFO, "stderr") << "Mux new session failed: " << error << endl;
        return 1;
      }
#else
      uint32_t sessionId = 0;
      uint32_t exitStatus = 255;
      string error;
      if (!passenger.newSession(command, wantTty, -1, -1, -1, &sessionId,
                                &error, &exitStatus)) {
        CLOG(INFO, "stderr") << "Mux new session failed: " << error << endl;
        return 1;
      }
#endif
      return static_cast<int>(exitStatus);
    }

    if (result.count("V")) {
      CLOG(INFO, "stdout") << openSshCompatibilityVersionLine() << endl;
      return 0;
    }

    if (result.count("kill") &&
        (result.count("name") || result.count("attach") ||
         result.count("list") || result.count("host"))) {
      CLOG(INFO, "stderr")
          << "--kill takes a saved session name; it cannot be combined with "
             "--name, --attach, --list, or a host"
          << endl;
      return 1;
    }

    if (result.count("no-persist") &&
        (result.count("name") || result.count("attach") ||
         result.count("kill"))) {
      CLOG(INFO, "stderr")
          << "--no-persist cannot be combined with --name, --attach, or "
             "--kill"
          << endl;
      return 1;
    }

    if (result.count("list")) {
      CLOG(INFO, "stdout") << left << setw(24) << "NAME" << ' ' << setw(34)
                           << "TITLE" << ' ' << setw(24) << "HOST" << ' '
                           << setw(8) << "PORT" << ' ' << "LAST SEEN" << endl;
      const int64_t now = static_cast<int64_t>(time(NULL));
      for (const auto& session : listSessions()) {
        CLOG(INFO, "stdout")
            << left << setw(24) << session.name << ' ' << setw(34)
            << displayTitle(session.title) << ' ' << setw(24) << session.host
            << ' ' << setw(8) << session.port << ' '
            << formatLastSeen(session.lastSeenAt, now) << endl;
      }
      return 0;
    }

    if (result.count("attach") &&
        (result.count("name") || result.count("host"))) {
      CLOG(INFO, "stderr") << "--attach takes a session name; it cannot be "
                              "combined with --name or a host"
                           << endl;
      return 1;
    }
    if (result.count("attach") &&
        (result.count("tunnel") || result.count("reversetunnel") ||
         result.count("dynamic") || result.count("forward-ssh-agent") ||
         result.count("jumphost") || muxParse.ssh.jumpHostSet ||
         !muxParse.ssh.localForwards.empty() ||
         !muxParse.ssh.remoteForwards.empty())) {
      CLOG(INFO, "stderr")
          << "--attach cannot be combined with port forwarding "
             "(--tunnel, -r, -L, -R, -D), --forward-ssh-agent, or a jumphost "
             "(-j/-J); reconnect without --attach to establish forwarding or "
             "a jumphost"
          << endl;
      return 1;
    }

    if (remotePtyDisabled(muxParse.ssh) &&
        (result.count("name") || result.count("attach"))) {
      CLOG(INFO, "stderr")
          << "-T/--no-pty sessions are not saved and cannot be named or "
             "reattached; drop --name/--attach"
          << endl;
      return 1;
    }

    const string earlyCommand = resolveRemoteCommand(
        argvSplit.commandOperands, result.count("command") > 0,
        result.count("command") ? result["command"].as<string>() : "");
    if (remoteCommandConflictsWithNoCommand(muxParse.ssh.noRemoteCommand,
                                            earlyCommand)) {
      CLOG(INFO, "stderr") << "-N cannot be combined with a remote command"
                           << endl;
      return 1;
    }

    int verboseLevel = muxParse.ssh.verboseCount;
    if (result.count("verbose")) {
      // --verbose=N wins over repeatable -v.
      verboseLevel = result["verbose"].as<int>();
    }
    el::Loggers::setVerboseLevel(verboseLevel);

    // silent Flag, since etclient doesn't read /etc/et.cfg file
    if (result.count("silent")) {
      defaultConf.setGlobally(el::ConfigurationType::Enabled, "false");
    }

    LogHandler::setupLogFiles(&defaultConf, result["logdir"].as<string>(),
                              "etclient", result.count("logtostdout"),
                              !result.count("logtostdout"));

    el::Loggers::reconfigureLogger("default", defaultConf);
    // set thread name
    el::Helpers::setThreadName("client-main");

    // Install log rotation callback
    el::Helpers::installPreRollOutCallback(LogHandler::rolloutHandler);

    GOOGLE_PROTOBUF_VERIFY_VERSION;
    srand(1);

    // -f backgrounds after the session is up. Fork before any worker thread
    // exists so the parent can wait, then exit, without duplicating threads.
    // The child signals once TerminalClient has connected.
#ifndef WIN32
    int backgroundWriteFd = -1;
    if (muxParse.ssh.background && result.count("host") && !result.count("G")) {
      int notifyPipe[2] = {-1, -1};
      if (pipe(notifyPipe) != 0) {
        CLOG(INFO, "stderr") << "Failed to background: pipe failed" << endl;
        return 1;
      }
      pid_t pid = fork();
      if (pid < 0) {
        CLOG(INFO, "stderr") << "Failed to background: fork failed" << endl;
        return 1;
      }
      if (pid > 0) {
        close(notifyPipe[1]);
        char byte = 0;
        ssize_t n = ::read(notifyPipe[0], &byte, 1);
        _exit(n == 1 && byte == 1 ? 0 : 1);
      }
      close(notifyPipe[0]);
      backgroundWriteFd = notifyPipe[1];
    }
#endif

    TelemetryService::create(result["telemetry"].as<bool>(), "", "Client");

    if (result.count("kill")) {
      const optional<SessionInfo> session =
          resolveSavedSession(result["kill"].as<string>());
      if (!session) {
        return 1;
      }
      const KillResult killResult = killSavedSession(*session);
      if (killResult == KillResult::INVALID_SESSION) {
        if (!deleteSavedSession(session->name)) {
          return 1;
        }
        CLOG(INFO, "stdout")
            << "Session '" << session->name
            << "' was already gone; removed stale record" << endl;
        return 0;
      }
      if (killResult == KillResult::FAILED) {
        CLOG(INFO, "stderr") << "Session '" << session->name
                             << "' was not removed; retry --kill or delete "
                                "~/.et/sessions/"
                             << session->name << " manually" << endl;
        return 1;
      }
      if (!deleteSavedSession(session->name)) {
        return 1;
      }
      CLOG(INFO, "stdout") << "Killed session '" << session->name << "'"
                           << endl;
      return 0;
    }

    if (result.count("attach")) {
      if (muxParse.ssh.forwardX11) {
        throw runtime_error("X11 forwarding requires a new ET session");
      }
      const optional<SessionInfo> session =
          resolveSavedSession(result["attach"].as<string>());
      if (!session) {
        return 1;
      }
      const string attachName = session->name;

      int attachKeepalive = extractSingleOptionWithDefault<int>(
          result, options, "keepalive", MAX_CLIENT_KEEP_ALIVE_DURATION);
      const AttachResult attachResult = attachSavedSession(
          attachName, *session,
          result.count("command") ? result["command"].as<string>() : "",
          result.count("noexit"), result.count("no-terminal"), attachKeepalive,
          /*consoleOverride=*/nullptr, /*drive=*/nullptr, hooks.onClientReady);
      if (attachResult == AttachResult::INVALID_SESSION) {
        deleteSavedSession(attachName);
        CLOG(INFO, "stderr")
            << "Session '" << attachName << "' is no longer running on "
            << session->host << endl;
        return 1;
      }
      if (attachResult == AttachResult::FAILED) {
        return 1;
      }
      return 0;
    }
    string username = "";
    if (result.count("username")) {
      username = result["username"].as<string>();
    }
    int destinationPort = result["port"].as<int>();
    string destinationHost;

    // Parse command-line argument
    if (!result.count("host")) {
      CLOG(INFO, "stderr") << "Missing host to connect to" << endl;
      CLOG(INFO, "stderr") << options.help({}) << endl;
      return 1;
    }
    string host_arg = result["host"].as<std::string>();
    ParsedEtDestination parsedDestination;
    try {
      parsedDestination = parseEtDestinationHost(host_arg);
    } catch (const std::logic_error&) {
      CLOG(INFO, "stderr") << "Invalid host positional arg: " << host_arg
                           << endl;
      return 1;
    }
    if (!parsedDestination.username.empty()) {
      username = parsedDestination.username;
    }
    // -l is the OpenSSH login name and wins over -u and user@.
    if (muxParse.ssh.loginNameSet) {
      username = muxParse.ssh.loginName;
    }
    if (parsedDestination.hasExplicitPort) {
      destinationPort = parsedDestination.port;
    }
    destinationHost = parsedDestination.host;
    // host_alias is used for the initiating ssh call, if sshd runs on a port
    // other than 22, either configure your .ssh/config with an alias with an
    // overridden port or pass --ssh-option Port=<sshd_port>
    string host_alias = destinationHost;

    const bool jumphostSpecified =
        result.count("jumphost") > 0 || muxParse.ssh.jumpHostSet;
    string jumphost =
        resolveJumpHost(muxParse.ssh, result.count("jumphost") > 0,
                        extractSingleOptionWithDefault<string>(result, options,
                                                               "jumphost", ""));
    if (strcasecmp(jumphost.c_str(), "none") == 0) {
      jumphost.clear();
    }
    if (result.count("ssh-config") && result.count("no-ssh-config")) {
      CLOG(INFO, "stderr")
          << "--ssh-config and --no-ssh-config are mutually exclusive" << endl;
      return 1;
    }
    string sshConfigPath;
    if (result.count("ssh-config")) {
      sshConfigPath = result["ssh-config"].as<string>();
      if (sshConfigPath != "none" &&
          !std::filesystem::path(sshConfigPath).is_absolute()) {
        CLOG(INFO, "stderr")
            << "--ssh-config must be an absolute path or 'none': "
            << sshConfigPath << endl;
        return 1;
      }
      if (sshConfigPath != "none" &&
          !SshSetupHandler::IsSshConfigPathSafeForProxyJump(sshConfigPath)) {
        CLOG(INFO, "stderr")
            << "--ssh-config must contain only ASCII letters, digits, '/', "
#ifdef WIN32
               "'\\\\', ':', "
#endif
               "'.', '_', and '-'; OpenSSH does not quote this path when "
               "propagating it through ProxyJump"
            << endl;
        return 1;
      }
      if (sshConfigPath != "none") {
        std::error_code configError;
        std::filesystem::file_status configStatus =
            std::filesystem::symlink_status(sshConfigPath, configError);
        bool regularFile = std::filesystem::is_regular_file(configStatus);
        bool readableFile = false;
        if (!configError && regularFile) {
          std::ifstream configFile(sshConfigPath);
          readableFile = configFile.good();
        }
        if (!readableFile) {
          CLOG(INFO, "stderr")
              << "--ssh-config must name a readable, non-symlink regular file"
              << endl;
          return 1;
        }
      }
    } else if (result.count("no-ssh-config")) {
      sshConfigPath = "none";
    }
    bool noSshConfig = sshConfigPath == "none";
    int keepaliveDuration = extractSingleOptionWithDefault<int>(
        result, options, "keepalive", MAX_CLIENT_KEEP_ALIVE_DURATION);
    if (keepaliveDuration < 1 ||
        keepaliveDuration > MAX_CLIENT_KEEP_ALIVE_DURATION) {
      CLOG(INFO, "stderr") << "Keep-alive duration must between 1 and "
                           << MAX_CLIENT_KEEP_ALIVE_DURATION << " seconds"
                           << endl;
      CLOG(INFO, "stderr") << options.help({}) << endl;
      return 1;
    }

    optional<int> disconnectTimeoutMinutes;
    if (result.count("disconnect-timeout")) {
      int minutes = result["disconnect-timeout"].as<int>();
      if (minutes < 0) {
        CLOG(INFO, "stderr")
            << "--disconnect-timeout must be a non-negative number of minutes"
            << endl;
        CLOG(INFO, "stderr") << options.help({}) << endl;
        return 1;
      }
      if (minutes > std::numeric_limits<int>::max() / 60) {
        CLOG(INFO, "stderr") << "--disconnect-timeout is too large" << endl;
        CLOG(INFO, "stderr") << options.help({}) << endl;
        return 1;
      }
      disconnectTimeoutMinutes = minutes;
    }

    if (!noSshConfig) {
      ssh_options_set(&sshConfigOptions, SSH_OPTIONS_HOST,
                      destinationHost.c_str());
      if (!username.empty()) {
        // "Match user" compares with the login name of the command line.
        ssh_options_set(&sshConfigOptions, SSH_OPTIONS_USER, username.c_str());
      }
      parseSelectedSshConfig(destinationHost, &sshConfigOptions, sshConfigPath);
      if (sshConfigOptions.host) {
        LOG(INFO) << "Parsed ssh config file, connecting to "
                  << sshConfigOptions.host;
        destinationHost = string(sshConfigOptions.host);
      }
    }

    // --name attaches if the session exists and creates it otherwise.
    optional<SessionInfo> namedSession;
    if (result.count("name")) {
      sessionName = result["name"].as<string>();
      if (!isValidSessionName(sessionName)) {
        CLOG(INFO, "stderr") << "Invalid session name: " << sessionName << endl;
        return 1;
      }
#ifdef WIN32
      CLOG(INFO, "stderr")
          << "Warning: Session persistence is unavailable on Windows until "
             "owner-only credential storage is configured"
          << endl;
      sessionName.clear();
#else
      try {
        namedSession = loadSession(sessionName);
      } catch (const std::exception& e) {
        CLOG(INFO, "stderr")
            << "Warning: Named session storage is unavailable: " << e.what()
            << ". Continuing without saving this session." << endl;
        sessionName.clear();
      }
#endif
    }

    // Parse username: cmdline > sshconfig > localuser
    if (username.empty()) {
      if (sshConfigOptions.username) {
        username = string(sshConfigOptions.username);
      } else {
        char* usernamePtr = ssh_get_local_username();
        username = string(usernamePtr);
        SAFE_FREE(usernamePtr);
      }
    }

    // Apply OpenSSH-style -o session options after config resolution so they
    // override file values. --ssh-option remains a separate bootstrap-ssh path.
    if (result.count("o")) {
      for (const auto& sessionOption : result["o"].as<std::vector<string>>()) {
        if (!applySessionOption(&sshConfigOptions, sessionOption)) {
          CLOG(INFO, "stderr")
              << "Invalid -o option: " << sessionOption << endl;
          return 1;
        }
        string key = sessionOption;
        size_t sep = key.find('=');
        if (sep == string::npos) {
          sep = key.find(' ');
        }
        if (sep != string::npos) {
          key = key.substr(0, sep);
        }
        key = lowercaseAscii(trimAsciiBlanks(std::move(key)));
        if (key == "hostname" && sshConfigOptions.host) {
          destinationHost = string(sshConfigOptions.host);
        } else if (key == "user" && sshConfigOptions.username) {
          username = string(sshConfigOptions.username);
        }
      }
    }

    const bool keepaliveExplicit = result.count("keepalive") > 0;
    if (!keepaliveExplicit &&
        sshConfigOptions.server_alive_interval >
            static_cast<unsigned long>(keepaliveDuration)) {
      LOG(INFO) << "ServerAliveInterval "
                << sshConfigOptions.server_alive_interval
                << "s is longer than ET's maximum keepalive of "
                << MAX_CLIENT_KEEP_ALIVE_DURATION << "s; using "
                << keepaliveDuration;
    }
    keepaliveDuration =
        resolveEtKeepaliveSeconds(keepaliveExplicit, keepaliveDuration,
                                  sshConfigOptions.server_alive_interval);
    // OpenSSH clears every forward at the end when this flag is yes, including
    // ones from the command line and ones that appeared after the keyword.
    applyClearAllForwardings(&sshConfigOptions);

    // -p is the sshd port. It overrides config and -o Port, and it does not
    // change the etserver port (that stays --port / host:port).
    if (muxParse.ssh.sshPortSet) {
      int sshPort = muxParse.ssh.sshPort;
      if (ssh_options_set(&sshConfigOptions, SSH_OPTIONS_PORT, &sshPort) != 0) {
        CLOG(INFO, "stderr") << "Invalid sshd port: " << sshPort << endl;
        return 1;
      }
    }

    if (result.count("G")) {
      CLOG(INFO, "stdout") << formatOpenSshResolvedConfig(
          host_alias, destinationHost, username, sshConfigOptions);
      return 0;
    }

    // Parse jumphost: cmd > sshconfig
    if (!jumphostSpecified && sshConfigOptions.ProxyJump &&
        strcasecmp(sshConfigOptions.ProxyJump, "none") != 0 &&
        jumphost.length() == 0) {
      string proxyjump = string(sshConfigOptions.ProxyJump);
      // Keep full ProxyJump value including SSH port for ssh -J command
      jumphost = proxyjump;
      LOG(INFO) << "ProxyJump found for dst in ssh config: " << proxyjump;
    }

    bool is_jumphost = false;
    SocketEndpoint socketEndpoint;
    if (!jumphost.empty()) {
      is_jumphost = true;
      LOG(INFO) << "Setting port to jumphost port";

      // Parse [user@]host[:sshport] format
      ParsedHostString parsed = parseHostString(jumphost);

      // Resolve jumphost aliases only when SSH configuration is enabled.
      // In --no-ssh-config mode, keep the command-line host and user exact.
      ResolvedSshConfig resolved =
          resolveSshConfigHost(parsed.host, sshConfigPath);
      if (resolved.hostname != parsed.host) {
        LOG(INFO) << "Resolved jumphost alias '" << parsed.host
                  << "' to hostname: " << resolved.hostname;
      }

      // Determine username: command-line > SSH config > local user
      string jumphostUser = parsed.user;
      if (jumphostUser.empty() && !resolved.username.empty()) {
        jumphostUser = resolved.username;
        LOG(INFO) << "Using jumphost username from SSH config: "
                  << jumphostUser;
      }
      if (jumphostUser.empty() && !noSshConfig) {
        char* localUsernamePtr = ssh_get_local_username();
        jumphostUser = string(localUsernamePtr);
        SAFE_FREE(localUsernamePtr);
      }

      // Reconstruct jumphost with resolved hostname for SSH -J flag
      jumphost = (jumphostUser.empty() ? "" : jumphostUser + "@") +
                 resolved.hostname + parsed.portSuffix;

      socketEndpoint.set_name(resolved.hostname);
      socketEndpoint.set_port(result["jport"].as<int>());
    } else {
      socketEndpoint.set_name(destinationHost);
      socketEndpoint.set_port(destinationPort);
    }

    bool forwardingRequested =
        result.count("tunnel") || result.count("reversetunnel") ||
        result.count("dynamic") || result.count("forward-ssh-agent") ||
        !muxParse.ssh.localForwards.empty() ||
        !muxParse.ssh.remoteForwards.empty();
#ifndef WIN32
    forwardingRequested = forwardingRequested ||
                          sshConfigOptions.forward_agent ||
                          !sshConfigOptions.local_forwards.empty();
#endif

    if (is_jumphost) {
      if (namedSession) {
        CLOG(INFO, "stderr")
            << "Session '" << sessionName
            << "' cannot be reattached through a jumphost because the saved "
               "record does not contain jumphost metadata; use --attach "
               "without a jumphost"
            << endl;
        return 1;
      }
      if (!result.count("no-persist")) {
        CLOG(INFO, "stderr")
            << "Warning: Sessions using a jumphost are not saved because the "
               "saved record does not contain jumphost metadata"
            << endl;
        sessionName.clear();
      }
    } else if (!result.count("name") && !result.count("no-persist") &&
               !remotePtyDisabled(muxParse.ssh)) {
      // Neither --attach nor a restarted etserver can resume a -T stream.
#ifdef WIN32
      CLOG(INFO, "stderr")
          << "Warning: Session persistence is unavailable on Windows until "
             "owner-only credential storage is configured"
          << endl;
#else
      sessionName = makeDefaultSessionName();
#endif
    }

    if (forwardingRequested && !sessionName.empty()) {
      CLOG(INFO, "stderr")
          << "Warning: Saved-session reattach restores the shell but does "
             "not recreate port or SSH agent forwarding"
          << endl;
    }

    shared_ptr<Console> console;
    string stdioForward = extractSingleOptionWithDefault<string>(
        result, options, "stdio-forward", "");
    // -t / -T / --no-pty: the later flag wins. None means the existing pty
    // path.
    const bool noPty = remotePtyDisabled(muxParse.ssh);
    string command = resolveConfiguredRemoteCommand(
        resolveRemoteCommand(
            argvSplit.commandOperands, result.count("command") > 0,
            result.count("command") ? result["command"].as<string>() : ""),
        sshConfigOptions.remote_command, muxParse.ssh.noRemoteCommand);
    const string commandOptionsError =
        remoteCommandOptionsError(muxParse.ssh, command, !stdioForward.empty());
    if (!commandOptionsError.empty()) {
      CLOG(INFO, "stderr") << commandOptionsError << endl;
      if (noPty && command.empty()) {
        CLOG(INFO, "stderr") << options.help({}) << endl;
      }
      return 1;
    }
    shared_ptr<ControlConsole> controlConsole;
    if (result.count("ctl")) {
      // Programmatic control mode: drive the session through a local socket
      // instead of a TTY.  ControlConsole is a Console, so TerminalClient is
      // unchanged.
      controlConsole.reset(new ControlConsole());
      console = controlConsole;
    } else if (!stdioForward.empty() || muxParse.ssh.noRemoteCommand ||
               result.count("no-terminal")) {
      // -W and -N do not attach a local shell. --no-terminal only hides the
      // local console; the remote shell still starts.
    } else if (noPty) {
      console.reset(new BinaryStdioConsole());
    } else {
      console.reset(new PseudoTerminalConsole());
    }

    /*
     * Resolve the control socket before either path connects, so a bad path
     * fails before a session exists, and announce it on the real stdout while
     * one still exists to announce on.  A persisted session is already named,
     * so the control socket takes that name and the two cannot drift apart;
     * only --no-persist needs a locally generated one.
     */
    string ctlName;
    string ctlSocketPath;
    std::function<void(TerminalClient&)> driveCtl;
    if (controlConsole) {
#ifdef WIN32
      CLOG(INFO, "stderr") << "--ctl is not supported on Windows" << endl;
      return 1;
#else
      ctlName = sessionName.empty()
                    ? (destinationHost + "-" + genRandomHandle())
                    : sessionName;
      try {
        if (result.count("ctl-socket")) {
          // Explicit location: honor it verbatim, creating parent dirs as
          // needed. Such a session won't appear in `etctl sessions` (it lives
          // outside the control dir); address it by path.
          ctlSocketPath = result["ctl-socket"].as<string>();
          size_t slash = ctlSocketPath.find_last_of('/');
          if (slash != string::npos && slash > 0) {
            control_paths::mkdirp0700(ctlSocketPath.substr(0, slash));
          }
        } else {
          control_paths::ensureControlDir();
          ctlSocketPath = control_paths::socketPathForName(ctlName);
        }
      } catch (const std::exception& e) {
        CLOG(INFO, "stderr")
            << "Could not prepare control socket: " << e.what() << endl;
        return 1;
      }
      // This name is starting, so whatever ended it last time no longer
      // applies; clear the note before anyone can read a stale one.
      session_tombstone::clear(ctlName);
      CLOG(INFO, "stdout") << "et control session: " << ctlName << endl;
      CLOG(INFO, "stdout") << "control socket: " << ctlSocketPath << endl;
      const string hostLabel = username.empty()
                                   ? destinationHost
                                   : (username + "@" + destinationHost);
      driveCtl = [&, hostLabel](TerminalClient& client) {
        runControlSession(client, controlConsole, ctlName, ctlSocketPath,
                          command, hostLabel);
      };
#endif
    }

    if (namedSession) {
      if (muxParse.ssh.forwardX11) {
        throw runtime_error("X11 forwarding requires a new ET session");
      }
      if (namedSession->host != socketEndpoint.name() ||
          namedSession->port != socketEndpoint.port()) {
        CLOG(INFO, "stderr") << "session " << sessionName << " is saved for "
                             << namedSession->host << ":" << namedSession->port
                             << "; use --attach " << sessionName
                             << " or a different --name" << endl;
        return 1;
      }

      const AttachResult attachResult = attachSavedSession(
          sessionName, *namedSession, command, result.count("noexit"),
          result.count("no-terminal"), keepaliveDuration, console, driveCtl,
          hooks.onClientReady);
      if (attachResult == AttachResult::ATTACHED) {
        return 0;
      }
      if (attachResult == AttachResult::FAILED) {
        return 1;
      }

      deleteSavedSession(sessionName);
      CLOG(INFO, "stderr") << "Session '" << sessionName
                           << "' is no longer running; creating a fresh session"
                           << endl;
    }

    shared_ptr<SocketHandler> clientSocket(new TcpSocketHandler());
    shared_ptr<SocketHandler> clientPipeSocket(new PipeSocketHandler());

    if (!ping(socketEndpoint, clientSocket)) {
      reportUnreachable(socketEndpoint, clientSocket);
      return 1;
    }

    string jServerFifo = "";
    if (result["jserverfifo"].as<string>() != "") {
      jServerFifo = result["jserverfifo"].as<string>();
    }

    string serverFifo = "";
    if (result["serverfifo"].as<string>() != "") {
      serverFifo = result["serverfifo"].as<string>();
    }
    std::vector<string> ssh_options;
    if (result.count("ssh-option")) {
      ssh_options = result["ssh-option"].as<std::vector<string>>();
    }
    appendBatchModeSshOption(&ssh_options, sshConfigOptions.batch_mode);
    string etterminal_path = "";
    if (result.count("macserver") > 0) {
      etterminal_path = "/usr/local/bin/etterminal";
    }
    if (result.count("terminal-path")) {
      etterminal_path = result["terminal-path"].as<string>();
    }

    bool forwardAgent = result.count("forward-ssh-agent") > 0;
    string sshSocket = "";
#ifndef WIN32
    if (sshConfigOptions.identity_agent) {
      sshSocket = string(sshConfigOptions.identity_agent);
    }
    forwardAgent |= sshConfigOptions.forward_agent;
#endif
    if (result.count("ssh-socket")) {
      sshSocket = result["ssh-socket"].as<string>();
    }
    TelemetryService::get()->logToDatadog("Session Started", el::Level::Info,
                                          __FILE__, __LINE__);
    // ClearAllForwardings drops -L/-R/-D as well as config forwards. The
    // config vectors were already emptied when the flag was applied.
    string tunnel_arg;
    string r_tunnel_arg;
    vector<string> dynamicForwards;
    if (!sshConfigOptions.clear_all_forwardings) {
      tunnel_arg = mergeForwardSpecs(
          extractSingleOptionWithDefault<string>(result, options, "tunnel", ""),
          muxParse.ssh.localForwards);
      r_tunnel_arg =
          mergeForwardSpecs(extractSingleOptionWithDefault<string>(
                                result, options, "reversetunnel", ""),
                            muxParse.ssh.remoteForwards);
      if (result.count("dynamic")) {
        dynamicForwards = result["dynamic"].as<vector<string>>();
      }
    }
    tunnel_arg = mergeForwardSpecs(tunnel_arg, sshConfigOptions.local_forwards);
    r_tunnel_arg =
        mergeForwardSpecs(r_tunnel_arg, sshConfigOptions.remote_forwards);
    for (const auto& dynamicForward : sshConfigOptions.dynamic_forwards) {
      dynamicForwards.push_back(dynamicForward);
    }
    vector<pair<string, string>> sessionEnv = mergeSessionEnvironment(
        sshConfigOptions.send_env, sshConfigOptions.env_vars,
        captureLocalEnviron());

    shared_ptr<SubprocessUtils> subprocessUtils = hooks.subprocessUtils;
    if (!subprocessUtils) {
      subprocessUtils = make_shared<SubprocessUtils>();
    }
    optional<X11Forward> x11Forward;
    if (muxParse.ssh.forwardX11) {
      if (is_jumphost) {
        throw runtime_error(
            "X11 forwarding through an ET jumphost is unsupported");
      }
      if (!stdioForward.empty() || muxParse.ssh.noRemoteCommand) {
        throw runtime_error(
            "X11 forwarding requires a remote shell or command");
      }
      x11Forward = prepareX11Forward(muxParse.ssh.trustX11, *subprocessUtils);
    }
    if (muxParse.ssh.forwardX11 || muxParse.ssh.disableX11) {
      ssh_options.insert(ssh_options.begin(), "ForwardX11=no");
    }
    SshSetupHandler sshSetupHandler(subprocessUtils, sshConfigPath);
    // -T uses BinaryStdioConsole so the remote command owns stdout. SSH
    // banners and shell prompts must stay off that channel.
    sshSetupHandler.setDisplayLoginOutput(console != nullptr && !noPty);
    const BootstrapSshPort bootstrapPort = bootstrapSshPort(muxParse.ssh);
    sshSetupHandler.setBootstrapOverrides(
        bootstrapPort.set, bootstrapPort.port, muxParse.ssh.identityFiles,
        muxParse.ssh.cipherSet ? muxParse.ssh.cipher : "");
    sshSetupHandler.setCaptureAgentSessionBinds(forwardAgent);
    pair<string, string> idpasskeypair;
    try {
      idpasskeypair = sshSetupHandler.SetupSsh(
          username, destinationHost, host_alias, destinationPort, jumphost,
          jServerFifo, result.count("kill-other-sessions") > 0, verboseLevel,
          etterminal_path, serverFifo, ssh_options);
    } catch (const runtime_error&) {
      // SetupSsh already printed a message without the ssh output.
      return 1;
    }

    // Save before connecting so a local failure leaves the session
    // recoverable.
    if (!sessionName.empty()) {
      try {
        SessionInfo sessionInfo;
        sessionInfo.name = sessionName;
        sessionInfo.host = socketEndpoint.name();
        sessionInfo.port = socketEndpoint.port();
        sessionInfo.id = idpasskeypair.first;
        sessionInfo.passkey = idpasskeypair.second;
        sessionInfo.savedAt = (int64_t)time(NULL);
        saveSession(sessionInfo, /*replaceExisting=*/false);
      } catch (const std::exception& se) {
        LOG(WARNING) << "Could not save session '" << sessionName
                     << "': " << se.what();
        CLOG(INFO, "stderr")
            << "Warning: Could not save session '" << sessionName
            << "': this connection will not be recoverable "
               "after the client exits"
            << endl;
        sessionName = "";
      }
    }

    TerminalClient terminalClient(
        clientSocket, clientPipeSocket, socketEndpoint, idpasskeypair.first,
        idpasskeypair.second, console, is_jumphost, tunnel_arg, r_tunnel_arg,
        forwardAgent, sshSocket, keepaliveDuration, sessionEnv, noPty, command,
        dynamicForwards, stdioForward,
        /*maxConnectAttempts=*/3,
        /*resumeSavedSession=*/false,
        [&sessionName]() {
          return sessionName.empty() || touchSession(sessionName);
        },
        [&sessionName](const string& title) {
          return sessionName.empty() || updateSessionTitle(sessionName, title);
        },
        disconnectTimeoutMinutes, muxParse.ssh.noRemoteCommand,
        sshConfigOptions.exit_on_forward_failure,
        sshSetupHandler.agentSessionBinds(), x11Forward);

#ifndef WIN32
    if (backgroundWriteFd >= 0) {
      ::setsid();
      int devnull = ::open("/dev/null", O_RDONLY);
      if (devnull >= 0) {
        ::dup2(devnull, STDIN_FILENO);
        if (devnull != STDIN_FILENO) {
          ::close(devnull);
        }
      }
      char ok = 1;
      if (::write(backgroundWriteFd, &ok, 1) != 1) {
        CLOG(INFO, "stderr") << "Failed to detach background client" << endl;
      }
      ::close(backgroundWriteFd);
      backgroundWriteFd = -1;
    }
#endif

    unique_ptr<MuxMaster> muxMaster;
    if (shouldBecomeMuxMaster(muxOptions)) {
      muxMaster = make_unique<MuxMaster>(muxOptions.controlPath,
                                         muxOptions.controlPersist);
      muxMaster->setPortForwardHandler(terminalClient.getPortForwardHandler());
      try {
        muxMaster->start();
        LOG(INFO) << "ControlMaster listening on " << muxOptions.controlPath;
      } catch (const std::exception& ex) {
        CLOG(INFO, "stderr")
            << "Failed to start ControlMaster: " << ex.what() << endl;
        return 1;
      }
    }
    if (hooks.onClientReady) {
      hooks.onClientReady(terminalClient);
    }
    int remoteExitStatus = 0;
    if (driveCtl) {
      driveCtl(terminalClient);
      sessionEndedByServer = terminalClient.sessionEndedByServer();
    } else {
      remoteExitStatus = terminalClient.run(command, result.count("noexit"));
      sessionEndedByServer = terminalClient.sessionEndedByServer();
    }

    if (muxMaster) {
      muxMaster->notifyPrimaryClientExited();
      if (muxOptions.controlPersist.enabled) {
        // Passenger attach is only available while ControlPersist keeps the
        // transport serviced; interactive primary sessions keep the console.
        bool handlerReady = false;
        terminalClient.serviceIdleUntil([&]() {
          // Register the handler on the first service tick so idleServicing
          // is already true before any passenger can attach.
          if (!handlerReady) {
            muxMaster->setPassengerSessionHandler(
                [&terminalClient](int inFd, int outFd, int errFd,
                                  const string& passengerCommand,
                                  bool /*wantTty*/) -> uint32_t {
                  terminalClient.beginPassengerWatch();
                  return terminalClient.runPassengerSession(inFd, outFd, errFd,
                                                            passengerCommand);
                });
            muxMaster->setPassengerCancelHandler([&terminalClient]() {
              terminalClient.cancelPassengerSession();
            });
            handlerReady = true;
          }
          return muxMaster->isRunning() && !muxMaster->persistExpired();
        });
      }
      muxMaster->stop();
    }

    // Any other exit leaves the remote shell running and reattachable.
    if (!sessionName.empty() && sessionEndedByServer) {
      deleteSavedSession(sessionName);
    }

    return remoteExitStatus;
  } catch (TunnelParseException& tpe) {
    handleParseException(tpe, options);
    exitCode = 1;
  } catch (cxxopts::exceptions::exception& oe) {
    handleParseException(oe, options);
    exitCode = 1;
  } catch (const std::exception& error) {
    LOG(INFO) << "Failed to set up or run the session";
    CLOG(INFO, "stderr") << error.what() << endl;
    exitCode = 1;
  } catch (...) {
    LOG(INFO) << "Failed to set up or run the session";
    CLOG(INFO, "stderr") << "Unknown error setting up or running the session"
                         << endl;
    exitCode = 1;
  }

  // Any other exit leaves the remote shell running and reattachable.
  if (!sessionName.empty() && sessionEndedByServer) {
    deleteSavedSession(sessionName);
  }

  return exitCode;
}
}  // namespace et
