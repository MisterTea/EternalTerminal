#include "ParseConfigFile.hpp"
#include "TestHeaders.hpp"

using namespace et;

namespace {
/** @brief Parses @p config for @p host and returns "user@hostname". */
string resolve(const string& config, const string& host,
               const string& commandLineUser = "") {
  const fs::path path =
      fs::temp_directory_path() / ("et_test_ssh_match_" + sole::uuid4().str());
  std::ofstream(path) << config;

  Options opts = {};
  ssh_options_set(&opts, SSH_OPTIONS_HOST, host.c_str());
  if (!commandLineUser.empty()) {
    ssh_options_set(&opts, SSH_OPTIONS_USER, commandLineUser.c_str());
  }
  parse_ssh_config_files(host.c_str(), &opts, {path.string()});
  const string result = string(opts.username ? opts.username : "") + "@" +
                        (opts.host ? opts.host : "");
  freeOptionsFields(&opts);
  fs::remove(path);
  return result;
}
}  // namespace

TEST_CASE("Match exec depends on the exit status", "[SSHConfig]") {
  const string config =
      "Match host laptop exec \"exit 1\"\n  HostName 10.0.0.1\n"
      "Match host laptop exec \"exit 0\"\n  HostName 10.0.0.2\n"
      "Host laptop\n  HostName laptop.example.com\n";
  REQUIRE(resolve(config, "laptop") == "@10.0.0.2");
  REQUIRE(resolve(config, "other") == "@other");

  REQUIRE(resolve("Match !exec \"exit 1\"\n  User me\n", "a") == "me@a");
  REQUIRE(resolve("Match !exec \"exit 0\"\n  User me\n", "a") == "@a");
}

TEST_CASE("Match does not take over the state of the block before it",
          "[SSHConfig]") {
  // At the top of the file, where options apply to every host
  REQUIRE(resolve("Match originalhost db\n  HostName 10.0.0.1\n", "web") ==
          "@web");
  REQUIRE(resolve("Match originalhost db\n  HostName 10.0.0.1\n", "db") ==
          "@10.0.0.1");
  // After a Host block for another host
  REQUIRE(resolve("Host web\n  User www\nMatch all\n  User me\n", "db") ==
          "me@db");
  REQUIRE(resolve("Host web\n  User www\nMatch all\n  User me\n", "web") ==
          "www@web");
}

TEST_CASE("Match user compares the login name instead of setting it",
          "[SSHConfig]") {
  const string config = "Match user git\n  HostName git.example.com\n";
  REQUIRE(resolve(config, "a", "git") == "git@git.example.com");
  REQUIRE(resolve(config, "a", "me") == "me@a");
  REQUIRE(resolve("User git\n" + config, "a") == "git@git.example.com");

  char* local = ssh_get_local_username();
  REQUIRE(local != nullptr);
  const string localUser = local;
  SAFE_FREE(local);
  REQUIRE(resolve("Match user " + localUser + "\n  User me\n", "a") == "me@a");
  REQUIRE(resolve("Match localuser " + localUser + "\n  User me\n", "a",
                  "git") == "git@a");
  REQUIRE(resolve("Match localuser " + localUser + "\n  HostName b\n", "a",
                  "git") == "git@b");
  REQUIRE(resolve("Match !localuser " + localUser + "\n  HostName b\n", "a") ==
          "@a");
}

TEST_CASE("Match host sees HostName and originalhost does not", "[SSHConfig]") {
  const string config =
      "Host db\n  HostName %h.example.com\n"
      "Match originalhost=*.example.com\n  User direct\n"
      "Match host *.EXAMPLE.com,!web.*\n  User corp\n";
  REQUIRE(resolve(config, "db") == "corp@db.example.com");
  REQUIRE(resolve(config, "Mail.Example.com") == "direct@Mail.Example.com");
  REQUIRE(resolve(config, "web") == "@web");
}

TEST_CASE("Match combines every criterion of the line", "[SSHConfig]") {
  const string config =
      "Match host \"a,b\" !user root # not as root\n  HostName c\n";
  REQUIRE(resolve(config, "a", "me") == "me@c");
  REQUIRE(resolve(config, "a", "root") == "root@a");
  REQUIRE(resolve(config, "not", "me") == "me@not");
}

TEST_CASE("Match leaves out what et cannot evaluate", "[SSHConfig]") {
  for (const string line : {"canonical all", "tagged work", "!tagged work",
                            "host", "", "nonsense a", "exec \"exit 0 # %C\""}) {
    INFO(line);
    REQUIRE(resolve("Match " + line + "\n  User me\n", "a") == "@a");
  }
}

TEST_CASE("Match final applies after everything else", "[SSHConfig]") {
  const string config =
      "Match final host *.example.com\n  User corp\n"
      "Match final all\n  User last\n"
      "Host db\n  HostName db.example.com\n"
      "Host web\n  User www\n";
  REQUIRE(resolve(config, "db") == "corp@db.example.com");
  REQUIRE(resolve(config, "web") == "www@web");
  REQUIRE(resolve(config, "other") == "last@other");
  REQUIRE(resolve("Match !final host a\n  User me\n", "a") == "me@a");
}

TEST_CASE("The second pass of Match final does not repeat values",
          "[SSHConfig]") {
  const fs::path path =
      fs::temp_directory_path() / ("et_test_ssh_match_" + sole::uuid4().str());
  std::ofstream(path) << "LocalForward 8080 localhost:80\n"
                         "RemoteForward 9090 localhost:90\n"
                         "DynamicForward 1080\n"
                         "SetEnv A=1\n"
                         "SendEnv LANG\n"
                         "Match final all\n"
                         "  SendEnv LC_*\n";
  Options opts = {};
  ssh_options_set(&opts, SSH_OPTIONS_HOST, "a");
  parse_ssh_config_files("a", &opts, {path.string()});
  CHECK(opts.local_forwards.size() == 1);
  CHECK(opts.remote_forwards.size() == 1);
  CHECK(opts.dynamic_forwards.size() == 1);
  CHECK(opts.env_vars.size() == 1);
  CHECK(opts.send_env == vector<string>{"LANG", "LC_*"});
  freeOptionsFields(&opts);
  fs::remove(path);
}

#ifndef WIN32
TEST_CASE("Match exec expands percent tokens", "[SSHConfig]") {
  auto holds = [](const string& test) {
    const string config =
        "Host a\n  HostName %h.example.com\n  Port 2200\n"
        "Match exec \"test " +
        test + "\"\n  User me\n";
    return resolve(config, "a") == "me@a.example.com";
  };
  REQUIRE(holds("%h = a.example.com"));
  REQUIRE_FALSE(holds("%h = a"));
  REQUIRE(holds("%k = a.example.com"));
  REQUIRE(holds("%n = a"));
  REQUIRE(holds("%p = 2200"));
  REQUIRE(holds("%i = $(id -u)"));
  REQUIRE(holds("%u = %r"));
  REQUIRE(holds("x%% = 'x%%'"));
  REQUIRE(holds("-n %l -a -n %L -a -d %d"));
}

TEST_CASE("Match exec only runs when the criteria before it hold",
          "[SSHConfig]") {
  const fs::path marker = fs::temp_directory_path() /
                          ("et_test_ssh_match_ran_" + sole::uuid4().str());
  const string config =
      "Match host a exec \"touch " + marker.string() + "\"\n  User me\n";
  REQUIRE(resolve(config, "b") == "@b");
  REQUIRE_FALSE(fs::exists(marker));
  REQUIRE(resolve(config, "a") == "me@a");
  REQUIRE(fs::exists(marker));
  fs::remove(marker);
}
#endif
