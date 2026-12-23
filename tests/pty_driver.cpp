// Dependency-free POSIX pseudo-terminal driver for the dbexplorer UI.
//
//   pty_driver --app <executable> --database <file> [--width N] [--height N]
//              [--workdir <dir>] [--home <dir>] [--setup SQL]
//              --steps <step>|<step>|... [--query SQL --expect VALUE]...
//              [--check integrity] [--check journal-absent]
//
// It exists because the keyboard tests drive `App::press()` and therefore cannot
// show whether the real screen loop survives a Ctrl+C. This one starts the real
// program on a real terminal, sizes that terminal, sends real bytes and reads
// real output, so a test can assert that the process is *alive* while it waits
// for an answer instead of assuming it.
//
// Steps, applied in order:
//   wait:<text>      match only bytes read after the last pre-action drain
//                    (or from startup before the first action)
//   see:<text>       the text must appear anywhere in the transcript so far
//   send:<text>      type <text>
//   key:<name>       ctrlc | ctrl<letter> | esc | enter | up | down | left |
//                    right | tab | backspace | f1..f12
//   signal:<name>    send HUP | INT | TERM to the program
//   alive[:ms]       the program must still be running for that long, with its
//                    output drained and kept: a short poll would return
//                    immediately from buffered data and miss a delayed exit
//   exited[:expect]  the program must terminate, and *how* it terminated is
//                    checked: `exited` means a normal exit with status 0,
//                    `exited:<n>` a normal exit with that status and
//                    `exited:signal` termination by a signal. Anything else --
//                    an unexpected status, a crash, an exec failure -- fails.
//   eof              close the terminal master (hang up)
//   hold:<sql>,<ms>  start a helper and wait for its transaction to be ready
//   released         wait for the helper to finish and release the lock
//
// Text matching strips ANSI escape sequences first: the UI paints colours and
// cursor moves between the characters of one word.
//
// Isolation: the database and the HOME directory live in a per-run subdirectory
// of `--workdir` (or of the system temporary directory) that only this process
// owns, named after its pid, and are removed when it finishes -- including when
// a step fails. Two CTest processes therefore cannot collide, and a scenario
// never starts from what an earlier run left behind.
//
// Exit status is 0 when every step succeeded, 1 otherwise, 2 for a usage error.
// Waits are bounded and the child is always reaped exactly once, so a failed
// step cannot leave an orphan behind.
//
//   pty_driver --print-key <name>     print the bytes `key:<name>` sends as hex
//   pty_driver --hold-lock <db> <sql> <milliseconds>
//                                    hold a transaction open, printing
//                                    "LOCKED" once it is held (used by the
//                                    BUSY scenarios; see `hold_lock` below)

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#if defined(__APPLE__)
// The same interfaces live in different headers on the two platforms.
#  include <util.h>
#else
#  include <pty.h>
#endif
#include <signal.h>
#include <sqlite3.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

// Every wait in this driver is bounded: a test that hangs is a test failure, not
// a stuck build.
constexpr int kStepTimeoutMilliseconds = 10000;
constexpr int kExitTimeoutMilliseconds = 10000;
// How long `alive` observes by default. The delayed loop exit this is meant to
// catch happened about a second after the key, so the window is wider than that.
constexpr int kAliveObservationMilliseconds = 2000;
// Upper bound on draining output that is already queued when an action runs.
// The drain stops as soon as a poll reports nothing new; the bound only stops a
// program that never stops writing from draining forever.
constexpr int kQueuedDrainLimitMilliseconds = 2000;

[[nodiscard]] std::string strip_ansi(const std::string& raw) {
  std::string out;
  out.reserve(raw.size());
  for (std::size_t i = 0; i < raw.size(); ++i) {
    const char c = raw[i];
    if (c == '\x1b' && i + 1 < raw.size()) {
      const char next = raw[i + 1];
      if (next == '[') {
        std::size_t j = i + 2;
        while (j < raw.size() && (raw[j] < 0x40 || raw[j] > 0x7e)) ++j;
        i = j;
        continue;
      }
      if (next == ']') {
        // OSC ... terminated by BEL or ST.
        std::size_t j = i + 2;
        while (j < raw.size() && raw[j] != '\a' && raw[j] != '\x1b') ++j;
        i = j;
        continue;
      }
      ++i;
      continue;
    }
    if (c == '\r' || c == '\n') continue;
    out.push_back(c);
  }
  return out;
}

// Collapses runs of spaces so a status line broken across padded cells still
// matches a plain phrase.
[[nodiscard]] std::string squeeze(const std::string& text) {
  std::string out;
  out.reserve(text.size());
  bool pending_space = false;
  for (const char c : text) {
    if (c == ' ') {
      pending_space = true;
      continue;
    }
    if (pending_space && !out.empty()) out.push_back(' ');
    pending_space = false;
    out.push_back(c);
  }
  return out;
}

[[nodiscard]] std::string trim(const std::string& text) {
  std::size_t first = 0;
  while (first < text.size() && (text[first] == ' ' || text[first] == '\t')) ++first;
  std::size_t last = text.size();
  while (last > first && (text[last - 1] == ' ' || text[last - 1] == '\t')) --last;
  return text.substr(first, last - first);
}

// How the child finished. One place decides this, so no other code path can
// signal a process that has already been reaped or read a status twice.
enum class Outcome { kRunning, kExited, kSignaled };

class Terminal {
 public:
  Terminal() = default;
  Terminal(const Terminal&) = delete;
  Terminal& operator=(const Terminal&) = delete;

  ~Terminal() { shutdown(); }

  // Starts `executable` on a new pseudo-terminal of the given size.
  bool start(const std::vector<std::string>& arguments, int width, int height,
             const std::string& home) {
    winsize size{};
    size.ws_col = static_cast<unsigned short>(width);
    size.ws_row = static_cast<unsigned short>(height);

    pid_t child = ::forkpty(&master_, nullptr, nullptr, &size);
    if (child < 0) {
      ::fprintf(stderr, "forkpty failed: %s\n", std::strerror(errno));
      return false;
    }
    if (child == 0) {
      // Child: this runs the program under test.
      if (!home.empty()) ::setenv("HOME", home.c_str(), 1);
      std::vector<char*> argv;
      argv.reserve(arguments.size() + 1);
      for (const auto& argument : arguments) argv.push_back(const_cast<char*>(argument.c_str()));
      argv.push_back(nullptr);
      ::execv(argv[0], argv.data());
      // A program that cannot be executed is a test failure, not a quiet exit.
      ::fprintf(stderr, "execv failed for %s: %s\n", argv[0], std::strerror(errno));
      ::_exit(127);
    }
    child_ = child;
    // The size has to be applied again: forkpty sets it, but a terminal that is
    // resized later would redraw at the wrong width.
    ::ioctl(master_, TIOCSWINSZ, &size);
    return true;
  }

  [[nodiscard]] bool running() {
    reap_once();
    return outcome_ == Outcome::kRunning;
  }

  // Sends bytes. A write to a terminal whose master is gone fails, and a step
  // that cannot type anything has to say so.
  bool send(const std::string& bytes) {
    const char* data = bytes.data();
    std::size_t remaining = bytes.size();
    while (remaining > 0) {
      const ssize_t written = ::write(master_, data, remaining);
      if (written < 0) {
        ::fprintf(stderr, "write to the terminal failed: %s\n", std::strerror(errno));
        return false;
      }
      if (written == 0) return false;
      data += written;
      remaining -= static_cast<std::size_t>(written);
    }
    return true;
  }

  void hang_up() {
    if (master_ >= 0) ::close(master_);
    master_ = -1;
  }

  // Keep queued output for diagnostics, but exclude it from the next wait.
  // Require a quiet poll before sending; neither an interrupted read nor the
  // overall drain deadline means the queue is empty.
  bool begin_action() {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(kQueuedDrainLimitMilliseconds);
    while (std::chrono::steady_clock::now() < deadline) {
      const auto result = read_some(20);
      if (result == ReadResult::Closed) return false;
      if (result == ReadResult::Quiet) {
        action_baseline_ = raw_.size();
        return true;
      }
    }
    return false;
  }

  // Waits until `needle` appears in what has been produced since the last
  // action. Matching the whole accumulated transcript would let an earlier frame
  // satisfy a step about a later one, so the search starts from a per-action
  // baseline. Everything stays in the transcript for diagnostics.
  bool wait_for_new(const std::string& needle, int timeout) {
    if (fresh_view().find(needle) != std::string::npos) return true;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout);
    while (std::chrono::steady_clock::now() < deadline) {
      read_some(100);
      if (fresh_view().find(needle) != std::string::npos) return true;
      if (!running()) return false;  // it died; nothing more will be drawn
    }
    return false;
  }

  [[nodiscard]] bool transcript_contains(const std::string& needle) const {
    return transcript_.find(needle) != std::string::npos;
  }

  // Observes for `milliseconds`, draining and keeping everything that arrives,
  // and reports whether the program is still alive at the end.
  bool observe_alive(int milliseconds) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    while (std::chrono::steady_clock::now() < deadline) {
      read_some(50);
      if (!running()) return false;
    }
    return running();
  }

  // Waits for the child to terminate. Returns its outcome; the status is only
  // meaningful for a terminated child.
  bool wait_for_exit(int timeout) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout);
    while (std::chrono::steady_clock::now() < deadline) {
      reap_once();
      read_some(50);
      if (outcome_ != Outcome::kRunning) return true;
      if (master_ < 0 && !running()) return true;
    }
    return false;
  }

  [[nodiscard]] Outcome outcome() const { return outcome_; }
  [[nodiscard]] int exit_status() const { return exit_status_; }
  [[nodiscard]] int terminating_signal() const { return terminating_signal_; }
  [[nodiscard]] const std::string& transcript() const { return transcript_; }
  [[nodiscard]] pid_t child_pid() const { return child_; }

  // A plain-text account of how the child ended, for failure diagnostics.
  [[nodiscard]] std::string outcome_description() const {
    switch (outcome_) {
      case Outcome::kRunning: return "still running";
      case Outcome::kExited: {
        if (exit_status_ < 0) return "exited (status unknown: reaped elsewhere)";
        return "exited with status " + std::to_string(exit_status_);
      }
      case Outcome::kSignaled:
        return "terminated by signal " + std::to_string(terminating_signal_);
    }
    return "unknown";
  }

 private:
  void reap_once() {
    if (outcome_ != Outcome::kRunning || child_ <= 0) return;
    int status = 0;
    pid_t result;
    do {
      result = ::waitpid(child_, &status, WNOHANG);
    } while (result == -1 && errno == EINTR);
    if (result < 0) {
      // ECHILD means somebody else already reaped it. That cannot happen here --
      // this class is the only reaper -- but treating it as "still running" would
      // hide the loss, so the child is recorded as gone without a status.
      if (errno == ECHILD) {
        outcome_ = Outcome::kExited;
        exit_status_ = -1;
      }
      return;
    }
    if (result == 0) return;  // still running
    if (WIFEXITED(status)) {
      outcome_ = Outcome::kExited;
      exit_status_ = WEXITSTATUS(status);
    } else {
      outcome_ = Outcome::kSignaled;
      terminating_signal_ = WTERMSIG(status);
    }
  }

  enum class ReadResult { Data, Quiet, Interrupted, Closed };

  ReadResult read_some(int timeout) {
    if (master_ < 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(timeout));
      return ReadResult::Closed;
    }
    pollfd descriptor{master_, POLLIN, 0};
    const int ready = ::poll(&descriptor, 1, timeout);
    if (ready == 0) return ReadResult::Quiet;
    if (ready < 0) return errno == EINTR ? ReadResult::Interrupted : ReadResult::Closed;
    char buffer[4096];
    const ssize_t got = ::read(master_, buffer, sizeof(buffer));
    if (got < 0 && errno == EINTR) return ReadResult::Interrupted;
    if (got <= 0) return ReadResult::Closed;
    raw_.append(buffer, static_cast<std::size_t>(got));
    transcript_ = squeeze(strip_ansi(raw_));
    return ReadResult::Data;
  }

  // Slice before normalizing so no pre-action bytes enter the match.
  [[nodiscard]] std::string fresh_view() const {
    return squeeze(strip_ansi(raw_.substr(action_baseline_)));
  }

  void shutdown() {
    if (master_ >= 0) ::close(master_);
    master_ = -1;
    reap_once();
    if (child_ <= 0 || outcome_ != Outcome::kRunning) return;
    // Never leave an orphan: give it a moment, then remove it.
    if (!wait_for_exit(500)) {
      ::kill(child_, SIGKILL);
      int status = 0;
      for (;;) {
        const pid_t result = ::waitpid(child_, &status, 0);
        if (result == child_ || (result < 0 && errno != EINTR)) break;
      }
      reap_once();
    }
  }

  int master_ = -1;
  pid_t child_ = -1;
  Outcome outcome_ = Outcome::kRunning;
  int exit_status_ = -1;
  int terminating_signal_ = 0;
  // Raw byte offset recorded immediately before the last action.
  std::size_t action_baseline_ = 0;
  std::string raw_;
  std::string transcript_;
};

// The bytes a named key produces. The sequences are the ones terminfo uses,
// which is what a real terminal sends: F1-F4 are `ESC O <letter>`, F5-F12 are
// `ESC [ <code> ~` with the documented codes.
[[nodiscard]] std::vector<std::string> named_key(const std::string& name) {
  if (name == "ctrlc") return {std::string(1, '\x03')};
  if (name == "ctrlz") return {std::string(1, '\x1a')};
  if (name == "esc") return {std::string(1, '\x1b')};
  if (name == "enter") return {std::string(1, '\r')};
  if (name == "up") return {"\x1b[A"};
  if (name == "down") return {"\x1b[B"};
  if (name == "right") return {"\x1b[C"};
  if (name == "left") return {"\x1b[D"};
  if (name == "tab") return {std::string(1, '\t')};
  if (name == "pagedown") return {"\x1b[6~"};
  if (name == "pageup") return {"\x1b[5~"};
  if (name == "backspace") return {std::string(1, '\x7f')};
  // A one-character name is that character, which is how the scenarios type the
  // plain-letter shortcuts (q quits the structure panel, n and y answer a
  // question).
  if (name.size() == 1) return {name};
  if (name.size() == 5 && name.compare(0, 4, "ctrl") == 0) {
    const char letter = name[4];
    if (letter >= 'a' && letter <= 'z') {
      return {std::string(1, static_cast<char>(letter - 'a' + 1))};
    }
  }
  if (name.size() > 1 && name[0] == 'f' &&
      name.substr(1).find_first_not_of("0123456789") == std::string::npos) {
    const int function = std::atoi(name.substr(1).c_str());
    if (function >= 1 && function <= 4) {
      return {"\x1bO" + std::string(1, static_cast<char>('P' + (function - 1)))};
    }
    // The codes terminfo assigns to F5..F12; F9 is 20, F10 is 21, F11 23, F12 24.
    static const int kFunctionCodes[8] = {15, 17, 18, 19, 20, 21, 23, 24};
    if (function >= 5 && function <= 12) {
      return {"\x1b[" + std::to_string(kFunctionCodes[function - 5]) + "~"};
    }
  }
  return {};
}

[[nodiscard]] std::string to_hex(const std::string& bytes) {
  static const char* digits = "0123456789abcdef";
  std::string out;
  for (const char c : bytes) {
    const auto value = static_cast<unsigned char>(c);
    out.push_back(digits[value >> 4]);
    out.push_back(digits[value & 0x0f]);
  }
  return out;
}

// Runs one query against the database from a connection of its own, so a test
// checks what was really persisted rather than what the UI claimed.
int verify_query(const std::string& path, const std::string& sql, const std::string& expected) {
  sqlite3* handle = nullptr;
  if (sqlite3_open_v2(path.c_str(), &handle, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
    std::cerr << "cannot open " << path << ": " << (handle ? sqlite3_errmsg(handle) : "?") << "\n";
    if (handle) sqlite3_close(handle);
    return 1;
  }
  sqlite3_stmt* statement = nullptr;
  int status = 0;
  if (sqlite3_prepare_v2(handle, sql.c_str(), -1, &statement, nullptr) != SQLITE_OK) {
    const std::string failure = sqlite3_errmsg(handle);
    sqlite3_close(handle);
    std::cerr << "cannot prepare: " << failure << "\n";
    return 1;
  }
  std::string value;
  if (sqlite3_step(statement) == SQLITE_ROW && sqlite3_column_count(statement) > 0) {
    const auto* text = sqlite3_column_text(statement, 0);
    value = text ? reinterpret_cast<const char*>(text) : "(null)";
  }
  sqlite3_finalize(statement);
  sqlite3_close(handle);
  if (trim(value) != expected) {
    std::cerr << "query `" << sql << "` returned \"" << trim(value) << "\", expected \""
              << expected << "\"\n";
    status = 1;
  }
  return status;
}

// Checks that no hot journal is left next to the database: after a clean end or
// a rolled-back session the file must be gone, which is what proves SQLite's
// recovery ran rather than being assumed.
int verify_no_journal(const std::string& path) {
  if (std::filesystem::exists(path + "-journal")) {
    std::cerr << "a hot journal is left next to " << path << "\n";
    return 1;
  }
  return 0;
}

// `PRAGMA integrity_check` from a connection of its own.
int verify_integrity(const std::string& path) {
  return verify_query(path, "PRAGMA integrity_check", "ok");
}

// Re-acquires a write transaction from outside the program under test. If the
// session it left behind still held the database, this cannot start.
int verify_writer_lock_acquirable(const std::string& path, const std::string& sql) {
  sqlite3* handle = nullptr;
  if (sqlite3_open_v2(path.c_str(), &handle, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
    std::cerr << "cannot open " << path << " for writing\n";
    if (handle) sqlite3_close(handle);
    return 1;
  }
  char* message = nullptr;
  const int status = sqlite3_exec(handle, sql.c_str(), nullptr, nullptr, &message);
  const std::string failure = status != SQLITE_OK ? sqlite3_errmsg(handle) : std::string{};
  if (message) sqlite3_free(message);
  sqlite3_close(handle);
  if (status != SQLITE_OK) {
    std::cerr << "cannot take a write transaction: " << failure << "\n";
    return 1;
  }
  return 0;
}

void usage() {
  std::cerr << "usage: pty_driver --app <exe> --database <file> [--width N] [--height N] "
               "[--workdir <dir>] [--home <dir>] [--setup SQL] --steps <s>|<s>|... "
               "[--query SQL --expect VALUE]... [--check integrity|journal-absent] "
               "[--peak-rss-report] [--peak-rss-budget-mib N]\n";
}

// Creates the fixture the scenario starts from. It runs before the program under
// test is spawned, on a connection that is closed again immediately.
bool prepare_database(const std::string& path, const std::string& statements) {
  // A scenario starts from a database that does not exist yet: reusing the file
  // from an earlier run would make the test depend on what it left behind.
  for (const char* suffix : {"", "-wal", "-shm", "-journal"}) {
    ::remove((path + suffix).c_str());
  }
  sqlite3* handle = nullptr;
  if (sqlite3_open(path.c_str(), &handle) != SQLITE_OK) {
    std::cerr << "cannot create " << "\n";
    if (handle) sqlite3_close(handle);
    return false;
  }
  char* message = nullptr;
  const int status = sqlite3_exec(handle, statements.c_str(), nullptr, nullptr, &message);
  // The message belongs to the handle, so it is read before the handle goes.
  const std::string failure = status != SQLITE_OK ? sqlite3_errmsg(handle) : std::string{};
  if (message) sqlite3_free(message);
  sqlite3_close(handle);
  if (status != SQLITE_OK) {
    std::cerr << "setup failed: " << failure << "\n";
    return false;
  }
  return true;
}

// Holds a transaction open on `database` until `hold_ms` elapsed. Used by
// the BUSY scenarios: the program under test then commits into a database that
// really is locked by another connection, instead of a lock that is hoped for.
int hold_lock(const std::string& database, const std::string& statements, int hold_ms) {
  sqlite3* handle = nullptr;
  if (sqlite3_open_v2(database.c_str(), &handle, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
    std::cerr << "cannot open " << database << " for the lock holder\n";
    if (handle) sqlite3_close(handle);
    return 1;
  }
  char* message = nullptr;
  const int status = sqlite3_exec(handle, statements.c_str(), nullptr, nullptr, &message);
  const std::string failure = status != SQLITE_OK ? sqlite3_errmsg(handle) : std::string{};
  if (message) sqlite3_free(message);
  if (status != SQLITE_OK) {
    std::cerr << "lock holder failed: " << failure << "\n";
    sqlite3_close(handle);
    return 1;
  }
  // The parent waits for this line, so the lock is demonstrably held before the
  // program under test is asked to commit.
  std::cout << "LOCKED" << std::flush;
  std::this_thread::sleep_for(std::chrono::milliseconds(hold_ms));
  sqlite3_exec(handle, "COMMIT;", nullptr, nullptr, nullptr);
  sqlite3_close(handle);
  return 0;
}

// Runs `--hold-lock` in the background and reports whether it announced the lock
// within the bound. Returns the child pid so the caller can wait for it.
bool start_lock_holder(const std::string& self, const std::string& database,
                       const std::string& statements, int hold_ms, pid_t* child) {
  std::string hold_ms_text = std::to_string(hold_ms);
  std::vector<char*> argv = {const_cast<char*>(self.c_str()),
                             const_cast<char*>("--hold-lock"),
                             const_cast<char*>(database.c_str()),
                             const_cast<char*>(statements.c_str()),
                             const_cast<char*>(hold_ms_text.c_str()),
                             nullptr};
  int pipes[2] = {-1, -1};
  if (::pipe(pipes) != 0) {
    std::cerr << "cannot create the lock-holder pipe: " << std::strerror(errno) << "\n";
    return false;
  }
  const pid_t forked = ::fork();
  if (forked < 0) {
    std::cerr << "cannot start the lock holder: " << std::strerror(errno) << "\n";
    ::close(pipes[0]);
    ::close(pipes[1]);
    return false;
  }
  if (forked == 0) {
    ::close(pipes[0]);
    ::dup2(pipes[1], STDOUT_FILENO);
    ::close(pipes[1]);
    ::execv(argv[0], argv.data());
    ::_exit(127);
  }
  ::close(pipes[1]);
  // Wait (bounded) for the child to say the lock is held.
  std::string marker;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  char buffer[64];
  while (marker.find("LOCKED") == std::string::npos &&
         std::chrono::steady_clock::now() < deadline) {
    pollfd descriptor{pipes[0], POLLIN, 0};
    const int ready = ::poll(&descriptor, 1, 100);
    if (ready > 0) {
      const ssize_t got = ::read(pipes[0], buffer, sizeof(buffer));
      if (got > 0) marker.append(buffer, static_cast<std::size_t>(got));
      if (got == 0) break;
    }
  }
  ::close(pipes[0]);
  *child = forked;
  if (marker.find("LOCKED") == std::string::npos) {
    std::cerr << "the lock holder never reported the lock\n";
    return false;  // the scenario cleanup owns the child
  }
  return true;
}

// A retry after BUSY must synchronize on lock release, not an estimated delay.
// On failure stop the holder instead of waiting out the rest of its timer.
bool finish_lock_holder(pid_t& child, bool cancel) {
  if (child <= 0) return false;
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(kStepTimeoutMilliseconds);
  const pid_t pid = child;
  child = -1;
  int status = 0;
  while (!cancel && std::chrono::steady_clock::now() < deadline) {
    const pid_t result = ::waitpid(pid, &status, WNOHANG);
    if (result == pid) return WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (result < 0 && errno != EINTR) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  ::kill(pid, SIGKILL);
  while (::waitpid(pid, &status, 0) == -1 && errno == EINTR) {}
  return false;
}

}  // namespace

// The peak RSS of terminated child processes, in MiB. The budget scenarios run
// the app as a child of this driver and read its peak after the reap: the
// session peak is an upper bound for the RSS at any moment of the run, so a
// budget met here is a budget met during the burst. `ru_maxrss` is bytes on
// macOS and kilobytes elsewhere. It aggregates every child the driver reaped,
// which is only this one app in scenarios without a lock holder.
double child_peak_rss_mib() {
  struct rusage reaped {};
  if (::getrusage(RUSAGE_CHILDREN, &reaped) != 0) return -1.0;
#if defined(__APPLE__)
  return static_cast<double>(reaped.ru_maxrss) / (1024.0 * 1024.0);
#else
  return static_cast<double>(reaped.ru_maxrss) / 1024.0;
#endif
}

int main(int argc, char** argv) {
  std::string app;
  std::string database;
  std::string home;
  std::string workdir;
  std::string steps;
  std::string setup;
  std::vector<std::pair<std::string, std::string>> queries;
  std::vector<std::string> checks;
  int width = 100;
  int height = 30;
  bool peak_rss_report = false;
  double peak_rss_budget_mib = -1.0;

  // `--print-key` is a mapping check, not a scenario: it prints the bytes and
  // stops, so a test can pin the encoding without a terminal.
  if (argc == 3 && std::string{argv[1]} == "--print-key") {
    const auto bytes = named_key(argv[2]);
    if (bytes.empty()) {
      std::cerr << "unknown key: " << argv[2] << "\n";
      return 2;
    }
    std::cout << to_hex(bytes[0]) << "\n";
    return 0;
  }
  // `--hold-lock <db> <sql> <ms>` is the BUSY-scenario helper described above.
  if (argc == 5 && std::string{argv[1]} == "--hold-lock") {
    return hold_lock(argv[2], argv[3], std::atoi(argv[4]));
  }

  for (int i = 1; i < argc; ++i) {
    const std::string argument{argv[i]};
    auto value_of = [&]([[maybe_unused]] const char* name) -> std::string {
      if (i + 1 >= argc) {
        usage();
        std::exit(2);
      }
      return argv[++i];
    };
    if (argument == "--app") app = value_of("--app");
    else if (argument == "--database") database = value_of("--database");
    else if (argument == "--home") home = value_of("--home");
    else if (argument == "--workdir") workdir = value_of("--workdir");
    else if (argument == "--steps") steps = value_of("--steps");
    else if (argument == "--setup") setup = value_of("--setup");
    else if (argument == "--query") {
      const std::string sql = value_of("--query");
      std::string expected;
      // `--expect` may follow its query directly, so the pair is consumed here
      // rather than left for the generic branch below.
      if (i + 2 < argc && std::string{argv[i + 1]} == "--expect") {
        expected = argv[i + 2];
        i += 2;
      }
      queries.emplace_back(sql, expected);
    }
    else if (argument == "--expect") { value_of("--expect"); }  // consumed by --query above
    else if (argument == "--check") checks.push_back(value_of("--check"));
    else if (argument == "--width") width = std::atoi(value_of("--width").c_str());
    else if (argument == "--height") height = std::atoi(value_of("--height").c_str());
    else if (argument == "--peak-rss-report") peak_rss_report = true;
    else if (argument == "--peak-rss-budget-mib") {
      peak_rss_budget_mib = std::atof(value_of("--peak-rss-budget-mib").c_str());
    }
    else { usage(); return 2; }
  }
  if (app.empty() || database.empty() || steps.empty()) {
    usage();
    return 2;
  }

  // Per-run isolation. The name carries the pid, so two CTest processes running
  // at the same time never touch the same files, and everything created here is
  // removed again on the way out -- including after a failed step.
  const std::string base = workdir.empty() ? std::string{std::filesystem::temp_directory_path()}
                                           : workdir;
  std::error_code code;
  std::filesystem::create_directories(base, code);
  const std::string run_directory =
      (std::filesystem::path{base} / ("pty-" + std::to_string(static_cast<long>(::getpid()))))
          .string();
  std::filesystem::create_directories(run_directory, code);
  // HOME is isolated per run as well: the application keeps its query history
  // there, and a shared directory would let one scenario see another's files.
  // An explicit `--home` is honoured instead, for a caller that manages it.
  std::string run_home = home.empty() ? (std::filesystem::path{run_directory} / "home").string()
                                      : home;
  std::filesystem::create_directories(run_home, code);
  const std::string database_path =
      (std::filesystem::path{run_directory} / std::filesystem::path{database}.filename()).string();
  struct RunCleanup {
    std::string directory;
    ~RunCleanup() {
      if (directory.empty()) return;
      std::error_code ignored;
      std::filesystem::remove_all(directory, ignored);
    }
  } cleanup{run_directory};

  if (!setup.empty() && !prepare_database(database_path, setup)) return 1;

  Terminal terminal;
  if (!terminal.start({app, database_path}, width, height, run_home)) return 1;

  int failures = 0;
  const auto parts = [&steps] {
    std::vector<std::string> out;
    std::string current;
    for (const char c : steps) {
      if (c == '|') { out.push_back(current); current.clear(); }
      else current.push_back(c);
    }
    out.push_back(current);
    return out;
  }();

  pid_t lock_holder = -1;
  for (const std::string& step : parts) {
    if (step.empty()) continue;
    const std::size_t colon = step.find(':');
    const std::string name = colon == std::string::npos ? step : step.substr(0, colon);
    const std::string argument = colon == std::string::npos ? std::string{} : step.substr(colon + 1);
    const bool action = name == "send" || name == "key" || name == "signal" || name == "eof";
    if (action && !terminal.begin_action()) {
      std::cerr << "step `" << step << "`: failed to drain queued terminal output\n";
      ++failures;
      break;
    }

    if (name == "wait") {
      if (!terminal.wait_for_new(argument, kStepTimeoutMilliseconds)) {
        std::cerr << "step `" << step << "`: never appeared after the last action"
                  << " (program " << terminal.outcome_description() << ")\n"
                  << "transcript: " << terminal.transcript() << "\n";
        ++failures;
      }
    } else if (name == "see") {
      if (!terminal.transcript_contains(argument)) {
        std::cerr << "step `" << step << "`: never appeared in the transcript\n"
                  << "transcript: " << terminal.transcript() << "\n";
        ++failures;
      }
    } else if (name == "send") {
      if (!terminal.send(argument)) {
        std::cerr << "step `" << step << "`: the terminal refused the input\n";
        ++failures;
      }
    } else if (name == "key") {
      const auto bytes = named_key(argument);
      if (bytes.empty()) {
        std::cerr << "unknown key: " << argument << "\n";
        ++failures;
      } else if (!terminal.send(bytes[0])) {
        std::cerr << "step `" << step << "`: the terminal refused the input\n";
        ++failures;
      }
    } else if (name == "alive") {
      const int milliseconds =
          argument.empty() ? kAliveObservationMilliseconds : std::atoi(argument.c_str());
      // A delayed loop exit is the failure this exists to catch, so the window is
      // an observation period, not a single poll that buffered data would end.
      if (!terminal.observe_alive(milliseconds)) {
        std::cerr << "step `" << step << "`: the program terminated while it should have waited\n"
                  << "transcript: " << terminal.transcript() << "\n";
        ++failures;
      }
    } else if (name == "exited") {
      const bool terminated = terminal.wait_for_exit(kExitTimeoutMilliseconds);
      // The status is evidence, not noise: a test that asserts "it terminated"
      // has to know *how* it terminated. A crash or an unexpected status is a
      // failure even when the process is gone.
      const std::string expect = argument.empty() ? "clean" : argument;
      std::cerr << "[pty_driver] program outcome:";
      if (terminal.outcome() == Outcome::kExited) {
        std::cerr << " normal exit " << terminal.exit_status();
      } else if (terminal.outcome() == Outcome::kSignaled) {
        std::cerr << " signal " << terminal.terminating_signal();
      } else {
        std::cerr << " still running";
      }
      std::cerr << "\n";
      if (!terminated) {
        std::cerr << "step `" << step << "`: the program did not terminate\n"
                  << "transcript: " << terminal.transcript() << "\n";
        ++failures;
      } else if (expect == "clean") {
        if (terminal.outcome() != Outcome::kExited || terminal.exit_status() != 0) {
          std::cerr << "step `" << step << "`: expected a normal exit with status 0\n";
          ++failures;
        }
      } else if (expect == "signal") {
        if (terminal.outcome() != Outcome::kSignaled) {
          std::cerr << "step `" << step << "`: expected termination by a signal\n";
          ++failures;
        }
      } else {
        const int expected_status = std::atoi(expect.c_str());
        if (terminal.outcome() != Outcome::kExited || terminal.exit_status() != expected_status) {
          std::cerr << "step `" << step << "`: expected a normal exit with status "
                    << expected_status << "\n";
          ++failures;
        }
      }
    } else if (name == "eof") {
      terminal.hang_up();
    } else if (name == "hold") {
      // `hold:<sql>|<milliseconds>` needs its own separator, so the arguments
      // use commas: the SQL is passed as one comma-free statement here.
      const std::size_t comma = argument.find(',');
      const std::string sql = comma == std::string::npos ? argument : argument.substr(0, comma);
      const int hold_ms = comma == std::string::npos ? 0 : std::atoi(argument.substr(comma + 1).c_str());
      if (lock_holder > 0 || sql.empty() || hold_ms <= 0) {
        std::cerr << "step `" << step << "`: usage is hold:<sql>,<milliseconds>\n";
        ++failures;
      } else if (!start_lock_holder(argv[0], database_path, sql, hold_ms, &lock_holder)) {
        ++failures;
      }
    } else if (name == "released") {
      if (!finish_lock_holder(lock_holder, false)) {
        std::cerr << "the lock holder did not finish normally\n";
        ++failures;
      }
    } else if (name == "signal") {
      // A signal to a terminal that is still there: the process can still draw
      // and still be answered, which is what makes this different from `eof`.
      int number = SIGKILL;
      if (argument == "HUP") number = SIGHUP;
      else if (argument == "INT") number = SIGINT;
      else if (argument == "TERM") number = SIGTERM;
      else { std::cerr << "unknown signal: " << argument << "\n"; ++failures; }
      if (failures == 0) {
        if (!terminal.running()) {
          std::cerr << "step `" << step << "`: the program had already terminated\n";
          ++failures;
        } else if (::kill(terminal.child_pid(), number) != 0) {
          std::cerr << "cannot signal the program: " << std::strerror(errno) << "\n";
          ++failures;
        }
      }
    } else {
      std::cerr << "unknown step: " << step << "\n";
      ++failures;
    }
    if (failures > 0) break;
  }

  // The lock holder is reaped here whatever happened above, so a failed scenario
  // cannot leave a process holding the database.
  if (lock_holder > 0 && !finish_lock_holder(lock_holder, failures != 0)) {
    if (failures == 0) std::cerr << "the lock holder did not finish normally\n";
    ++failures;
  }

  if (failures == 0) {
    for (const auto& [sql, expected] : queries) {
      failures = verify_query(database_path, sql, expected);
      if (failures != 0) break;
    }
  }
  if (failures == 0) {
    for (const std::string& check : checks) {
      if (check == "journal-absent") failures = verify_no_journal(database_path);
      else if (check == "integrity") failures = verify_integrity(database_path);
      else if (check == "writer-lock") {
        failures = verify_writer_lock_acquirable(
            database_path, "BEGIN IMMEDIATE; ROLLBACK;");
      } else {
        std::cerr << "unknown check: " << check << "\n";
        failures = 1;
      }
      if (failures != 0) break;
    }
  }
  if (peak_rss_report || peak_rss_budget_mib >= 0.0) {
    const double peak = child_peak_rss_mib();
    std::cerr << "[pty_driver] child peak RSS: " << peak << " MiB\n";
    if (peak_rss_budget_mib >= 0.0 && (peak < 0.0 || peak > peak_rss_budget_mib)) {
      std::cerr << "peak RSS " << peak << " MiB exceeds the budget of "
                << peak_rss_budget_mib << " MiB\n";
      failures = 1;
    }
  }
  return failures == 0 ? 0 : 1;
}
