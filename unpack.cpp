// Command-line version.
// Exit codes: 0 done, 1 error, 3 stopped with progress saved.
#include "engine.h"
#include "platform.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#endif
using std::string;

static const char* kUsage =
  "Usage: unpack [--every MB] [--on-error ask|wait|quit] [--overwrite] [--skip-unsupported]\n              OUTDIR ARCHIVE...\n";

struct Cli : Host {
  string onError = "ask"; bool replace = false, partial = false;
  void message(const string& t) override { printf("%s\n", t.c_str()); fflush(stdout); }
  void progress(uint64_t, uint64_t) override {}
  void paused(bool) override {}
  bool overwrite(const string&) override { return replace; }
  bool skip(const string& why) override { if (partial) message(why); return partial; }
  bool problem(const string& why) override {
    fprintf(stderr, "\nPaused: %s\n", why.c_str()); fflush(stderr);
    if (onError == "wait") { for (int i = 0; i < 10 && !stop; i++) sleepMs(100); return true; }
    if (onError == "quit") return false;
    fprintf(stderr, "Fix the problem, then press Enter to continue, or type q to stop: "); fflush(stderr);
    char line[64]; return fgets(line, sizeof line, stdin) && line[0] != 'q';
  }
};
static Cli g_cli;
#ifdef _WIN32
static BOOL WINAPI onConsole(DWORD) { g_cli.stop = true; Sleep(4000); return TRUE; }  // time to save before the window closes
#else
static void onSignal(int) { g_cli.stop = true; }
#endif

static int run(const std::vector<string>& args) {
  std::vector<string> a; bool bad = false;
  for (size_t i = 0; i < args.size(); i++) {
    const string& s = args[i]; bool more = i + 1 < args.size();
    if (s == "--every" && more) { g_cli.every = strtoull(args[++i].c_str(), nullptr, 10) << 20; if (!g_cli.every) bad = true; }
    else if (s == "--on-error" && more) g_cli.onError = args[++i];
    else if (s == "--overwrite") g_cli.replace = true;
    else if (s == "--skip-unsupported") g_cli.partial = true;
    else if (s.compare(0, 2, "--") == 0) bad = true;
    else a.push_back(s);
  }
  if (bad || a.size() < 2 || (g_cli.onError != "ask" && g_cli.onError != "wait" && g_cli.onError != "quit")) { fputs(kUsage, stderr); return 1; }
  try { unpackAll({a.begin() + 1, a.end()}, a[0], g_cli); return 0; }
  catch (Stopped&) { fprintf(stderr, "\nStopped. Progress is saved; run the same command to continue.\n"); return 3; }
  catch (std::exception& e) { fprintf(stderr, "\nError: %s\n", e.what()); return 1; }
}

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
  SetConsoleOutputCP(CP_UTF8);
  SetConsoleCtrlHandler(onConsole, TRUE);
  std::vector<string> a; for (int i = 1; i < argc; i++) a.push_back(narrow(argv[i]));
  return run(a);
}
#else
int main(int argc, char** argv) {
  struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_handler = onSignal;
  sigaction(SIGINT, &sa, nullptr); sigaction(SIGTERM, &sa, nullptr);
  return run({argv + 1, argv + argc});
}
#endif
