// Runs the unified-buffer program: exit codes, argument checking, the shell.
#include "test_framework.hpp"
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#if defined(_WIN32)
#define UB_POPEN _popen
#define UB_PCLOSE _pclose
#else
#include <sys/wait.h>
#define UB_POPEN popen
#define UB_PCLOSE pclose
#endif

namespace {

struct Run { int code = -1; std::string out; };

Run run(const std::string& args) {
  std::string line = "\"" UB_CLI_PATH "\" " + args + " 2>&1";
#if defined(_WIN32)
  line = "\"" + line + "\"";  // cmd.exe strips one pair of quotes
#endif
  Run r;
  FILE* p = UB_POPEN(line.c_str(), "r");
  if (!p) return r;
  char buf[4096];
  for (std::size_t n; (n = std::fread(buf, 1, sizeof(buf), p)) > 0;) r.out.append(buf, n);
  r.code = UB_PCLOSE(p);
#if !defined(_WIN32)
  r.code = WIFEXITED(r.code) ? WEXITSTATUS(r.code) : -1;
#endif
  return r;
}

void expect(const std::string& args, int code, const std::string& text) {
  const Run r = run(args);
  const bool good = r.code == code && r.out.find(text) != std::string::npos;
  if (!good) std::printf("  '%s' -> exit %d: %s\n", args.c_str(), r.code, r.out.c_str());
  CHECK_TRUE(good);
}

void test_exit_codes() {
  expect("info", 0, "unified-buffer 1.0.0");
  expect("stats --json", 0, "\"active_buffers\":0");
  expect("--json stats", 0, "\"active_buffers\":0");
  expect("selftest", 0, "PASS");
  expect("alloc 4096", 0, "size=4096 domain=HOST");
  expect("alloc 4096 shared --nopool", 0, "domain=SHARED_HOST");
  expect("alloc --nopool 4096", 0, "size=4096 domain=HOST");
  expect("nonsense", 1, "unknown command: nonsense");
  expect("alloc", 1, "usage: alloc");
  expect("alloc 0", 1, "alloc failed: allocation: zero-size request");
  expect("free 7", 1, "no handle id=7");
}

void test_arguments_are_checked() {
  expect("alloc 12abc", 1, "invalid size: 12abc");
  expect("alloc -5", 1, "invalid size: -5");
  expect("alloc 4096 hosst", 1, "unknown domain: hosst");
  expect("alloc 4096 host --nopol", 1, "unknown option for alloc: --nopol");
  expect("stats --jsn", 1, "unknown option for stats: --jsn");
}

void test_shell() {
  const auto script = std::filesystem::temp_directory_path() / ("ub-cli-" + std::to_string(std::rand()) + ".txt");
  { std::ofstream f(script); f << "alloc 4096\nselftest\n\nmigrate 1 pinnd\nmigrate 1 shared\ninspect 1\nfree 1\nquit\n"; }
  const Run r = run("< \"" + script.string() + "\"");
  std::error_code ec;
  std::filesystem::remove(script, ec);
  CHECK_EQ(r.code, 0);
  CHECK_TRUE(r.out.find("unknown domain: pinnd") != std::string::npos);
  // The buffer of the session is not a leak of the self-test.
  CHECK_TRUE(r.out.find("selftest: PASS") != std::string::npos);
  // The empty line did not end the session.
  CHECK_TRUE(r.out.find("migrated id=1 -> SHARED_HOST new_gen=2") != std::string::npos);
  CHECK_TRUE(r.out.find("freed id=1") != std::string::npos);
  CHECK_TRUE(r.out.find("bye") != std::string::npos);
}

}  // namespace

int main() {
  test_exit_codes();
  test_arguments_are_checked();
  test_shell();
  return ubtest::report("cli");
}
