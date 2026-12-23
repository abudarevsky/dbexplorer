// One half of the interprocess query-history test: a small, standalone process
// that opens a shared history file, waits at a FIFO barrier for its peer, then
// appends (and periodically saves) so two real processes overlap on one file.
//
// The barrier is IPC, not a sleep: this process reports that it is ready by
// writing to a FIFO and then blocks reading its gate FIFO until the parent
// releases it. `alarm()` bounds the wait, so a peer that never appears ends this
// process instead of hanging the CTest run.
//
// Usage:
//   history_process_helper --history <file> --ready <fifo> --gate <fifo>
//                          --report <file> --label <text> [--statements N]
//                          [--shared] [--load-first] [--hold] [--no-gate]
//
//   --hold        take the exclusive history lock and keep it until released
//   --no-gate     report readiness and write immediately, without waiting
//
// The report is a plain `key=value` listing the parent reads after reap():
// `ok`, `error`, `entries`, `recovered`.
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

#include "dbexplorer/services/query_history.hpp"

namespace {

struct Options {
  std::filesystem::path history;
  std::filesystem::path ready;
  std::filesystem::path gate;
  std::filesystem::path report;
  std::string label = "worker";
  int statements = 5;
  bool shared_statement = false;
  bool load_first = false;
  // `--hold` turns this process into the lock holder: it takes the exclusive
  // history lock and keeps it until the parent releases it, which is how the test
  // shows a peer really waits instead of publishing over it.
  bool hold_lock = false;
  // `--no-gate` reports readiness and writes straight away, for the process that
  // is expected to be blocked by somebody else's lock.
  bool skip_gate = false;
};

[[noreturn]] void die(const std::string& message, int status = 2) {
  std::fprintf(stderr, "history_process_helper: %s\n", message.c_str());
  std::exit(status);
}

Options parse_options(int argc, char** argv) {
  Options options;
  for (int index = 1; index < argc; ++index) {
    const std::string argument = argv[index];
    auto value = [&](const char* name) -> std::string {
      if (index + 1 >= argc) die(std::string{name} + " needs a value");
      return std::string{argv[++index]};
    };
    if (argument == "--history") {
      options.history = value("--history");
    } else if (argument == "--ready") {
      options.ready = value("--ready");
    } else if (argument == "--gate") {
      options.gate = value("--gate");
    } else if (argument == "--report") {
      options.report = value("--report");
    } else if (argument == "--label") {
      options.label = value("--label");
    } else if (argument == "--statements") {
      options.statements = std::atoi(value("--statements").c_str());
    } else if (argument == "--shared") {
      options.shared_statement = true;
    } else if (argument == "--load-first") {
      options.load_first = true;
    } else if (argument == "--hold") {
      options.hold_lock = true;
    } else if (argument == "--no-gate") {
      options.skip_gate = true;
    } else {
      die("unknown argument " + argument);
    }
  }
  if (options.history.empty() || options.ready.empty() || options.gate.empty() ||
      options.report.empty()) {
    die("--history, --ready, --gate and --report are all required");
  }
  if (options.statements < 0) die("--statements must not be negative");
  return options;
}

// Writes the whole string: a short write to a pipe would truncate the message the
// parent is waiting for.
bool write_all(int descriptor, const std::string& text) {
  std::size_t written = 0;
  while (written < text.size()) {
    const ssize_t chunk = ::write(descriptor, text.data() + written, text.size() - written);
    if (chunk <= 0) {
      if (chunk < 0 && errno == EINTR) continue;
      return false;
    }
    written += static_cast<std::size_t>(chunk);
  }
  return true;
}

// Reports readiness on `ready`. A blocking open that never completes would hang the
// whole CTest run, so SIGALRM (default action: terminate) bounds every wait here.
void signal_ready(const Options& options) {
  ::alarm(25);
  const int ready_fd = ::open(options.ready.c_str(), O_WRONLY);
  if (ready_fd < 0) {
    die("cannot open the ready barrier " + options.ready.string() + ": " +
        std::system_error(errno, std::generic_category()).what(), 3);
  }
  if (!write_all(ready_fd, options.label + " ready\n")) {
    ::close(ready_fd);
    die("cannot report readiness on " + options.ready.string(), 3);
  }
  ::close(ready_fd);
}

// Blocks on `gate` until the parent releases this process. Both ends are FIFOs, so
// the overlap between the two processes is arranged by another process rather than
// guessed at with a sleep.
void wait_for_gate(const Options& options) {
  const int gate_fd = ::open(options.gate.c_str(), O_RDONLY);
  if (gate_fd < 0) {
    die("cannot open the gate barrier " + options.gate.string() + ": " +
        std::system_error(errno, std::generic_category()).what(), 3);
  }
  char released = 0;
  // The parent may exit without writing (a failed run); whatever happens, this
  // process must not stay blocked forever.
  while (::read(gate_fd, &released, 1) < 0 && errno == EINTR) {
  }
  ::close(gate_fd);
  ::alarm(0);
}

// Takes the exclusive history lock and keeps it until `gate` is released. This is
// what an instance of the application does for the whole of one write cycle (the
// `<path>.lock` sibling and `flock(LOCK_EX)`, documented in the query history
// header), and holding it from a second process is the only way to show that a
// peer waits for the lock instead of publishing over it.
void hold_the_lock(const Options& options) {
  ::alarm(25);
  const auto lock_path = std::filesystem::path{options.history.string() + ".lock"};
  const int descriptor = ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
  if (descriptor < 0) {
    die("cannot open the lock file " + lock_path.string() + ": " +
        std::system_error(errno, std::generic_category()).what(), 3);
  }
  if (::flock(descriptor, LOCK_EX) != 0) {
    ::close(descriptor);
    die("cannot take the lock on " + lock_path.string() + ": " +
        std::system_error(errno, std::generic_category()).what(), 3);
  }
  // The parent learns from this message that the lock is really held.
  signal_ready(options);
  wait_for_gate(options);
  ::flock(descriptor, LOCK_UN);
  ::close(descriptor);
  ::alarm(0);
}

void write_report(const Options& options, bool published, const std::string& error,
                  bool recovered, std::size_t entries) {
  std::ofstream report{options.report, std::ios::binary | std::ios::trunc};
  if (!report) die("cannot write the report " + options.report.string(), 4);
  report << "label=" << options.label << "\n"
         << "ok=" << (published ? 1 : 0) << "\n"
         << "error=" << error << "\n"
         << "recovered=" << (recovered ? 1 : 0) << "\n"
         << "entries=" << entries << "\n";
  if (!report) die("cannot finish the report " + options.report.string(), 4);
}

}  // namespace

int main(int argc, char** argv) {
  const Options options = parse_options(argc, argv);

  if (options.hold_lock) {
    hold_the_lock(options);
    write_report(options, true, {}, false, 0);
    return 0;
  }

  dbexplorer::services::QueryHistory history{options.history};
  if (options.load_first) history.load();

  signal_ready(options);
  if (!options.skip_gate) wait_for_gate(options);
  ::alarm(0);

  // The statement both processes write. In the same-second scenario the two
  // processes record it at the same moment, so the merge must keep a single
  // occurrence instead of duplicating or dropping it.
  if (options.shared_statement && !history.append("SELECT shared statement")) {
    write_report(options, false, history.last_error(), history.recovered_this_session(),
                 history.entries().size());
    return 1;
  }

  bool ok = true;
  for (int index = 0; index < options.statements; ++index) {
    const std::string statement =
        "SELECT " + options.label + " statement " + std::to_string(index);
    // `append()` and `save()` are both public writes; running them interleaved is
    // what makes the two processes overlap on the same file.
    ok = history.append(statement) && ok;
    if (index % 3 == 2) ok = history.save() && ok;
  }
  ok = history.save() && ok;

  write_report(options, ok, history.last_error(), history.recovered_this_session(),
               history.entries().size());
  return ok ? 0 : 1;
}
