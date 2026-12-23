#include "dbexplorer/services/query_history.hpp"

#include <fcntl.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>

#include <sys/file.h>

#include <unistd.h>

#include "dbexplorer/services/export_options.hpp"
#include "dbexplorer/services/sql_statements.hpp"

namespace dbexplorer::services {

namespace {

std::string current_timestamp() {
  const auto now = std::time(nullptr);
  std::tm local{};
  if (localtime_r(&now, &local) == nullptr) return {};
  char buffer[32];
  if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%S", &local) == 0) return {};
  return buffer;
}

// The name of a refused point, so an injected failure says which operation the
// cycle stopped at.
const char* fault_name(HistoryFault point) {
  switch (point) {
    case HistoryFault::LockOpen:
      return "lock-open";
    case HistoryFault::LockAcquire:
      return "lock-acquire";
    case HistoryFault::RecoveryRename:
      return "recovery-rename";
    case HistoryFault::TemporaryOpen:
      return "temporary-open";
    case HistoryFault::Write:
      return "write";
    case HistoryFault::Flush:
      return "flush";
    case HistoryFault::Close:
      return "close";
    case HistoryFault::Publish:
      return "publish";
    case HistoryFault::Cleanup:
      return "cleanup";
  }
  return "operation";
}

// Applies the seams to `point`, throwing on an `Interrupt` and returning false on
// a `Refuse` (with the reason written to `error`). A `Pass` returns true.
bool history_fault_gate(const QueryHistoryFaultSeams* faults, HistoryFault point,
                        const std::string& path, std::string& error) {
  int fault_error = 0;
  const auto action = query_history_fault_action(faults, point, path, fault_error);
  switch (action) {
    case HistoryFaultAction::Pass:
      return true;
    case HistoryFaultAction::Refuse:
      error = std::string{fault_name(point)} + " of " + path + " was refused: " +
              history_fault_error_text(fault_error);
      return false;
    case HistoryFaultAction::Interrupt:
      throw std::runtime_error("the " + std::string{fault_name(point)} + " of " + path +
                               " was interrupted");
  }
  return true;
}

// Removes the temporary a writer owns. Refusing to remove it is reported through
// `error` rather than swallowed: the writer then says exactly which file stayed
// behind instead of claiming a clean failure.
void remove_temporary(const std::filesystem::path& temporary,
                      const QueryHistoryFaultSeams* faults, std::string& error) {
  std::error_code code;
  int fault_error = 0;
  if (query_history_fault_action(faults, HistoryFault::Cleanup, temporary.string(),
                                 fault_error) == HistoryFaultAction::Refuse) {
    error = "the temporary file " + temporary.string() +
            " could not be removed: " + history_fault_error_text(fault_error);
    return;
  }
  std::filesystem::remove(temporary, code);
  if (code) {
    error = "the temporary file " + temporary.string() + " could not be removed: " +
            code.message();
  }
}

// Writes `text` to `path` through a sibling temporary file, then renames it into
// place. A crash mid-write therefore cannot leave a half-written history behind,
// and a failure leaves the previous file exactly as it was. Every step can be
// refused through the seams, and an interruption unwinds through the scope guard
// that owns the temporary, so no debris and no partial publication survives.
bool write_document(const std::filesystem::path& path, const std::string& text,
                    const QueryHistoryFaultSeams* faults, std::string& error) {
  static std::atomic<unsigned> counter{0};
  const std::filesystem::path temporary =
      path.string() + ".tmp-" + std::to_string(static_cast<unsigned long>(::getpid())) + "-" +
      std::to_string(counter.fetch_add(1));

  // Owns the temporary from the moment it exists: whatever happens next, it is
  // either published or removed, and a removal the operating system refuses is
  // reported instead of ignored.
  struct TemporaryOwner {
    std::filesystem::path path;
    const QueryHistoryFaultSeams* faults;
    bool published = false;
    std::string* cleanup_error;
    ~TemporaryOwner() {
      if (published || path.empty()) return;
      // Both facts are reported: why the write failed *and* what stayed behind.
      std::string cleanup;
      remove_temporary(path, faults, cleanup);
      if (cleanup.empty()) return;
      if (!cleanup_error->empty()) cleanup_error->append("; also ");
      cleanup_error->append(cleanup);
    }
  } owner{temporary, faults, false, &error};

  if (!history_fault_gate(faults, HistoryFault::TemporaryOpen, temporary.string(), error)) {
    return false;
  }
  std::ofstream output{temporary, std::ios::binary | std::ios::trunc};
  if (!output.is_open()) {
    error = "Cannot open " + temporary.string() + " for writing";
    return false;
  }
  if (!history_fault_gate(faults, HistoryFault::Write, temporary.string(), error)) {
    return false;
  }
  output << text;
  output.flush();
  if (!output) {
    error = "Cannot write " + temporary.string();
    output.close();
    return false;
  }
  if (!history_fault_gate(faults, HistoryFault::Flush, temporary.string(), error)) {
    return false;
  }
  output.flush();
  if (!output) {
    error = "Cannot flush " + temporary.string();
    output.close();
    return false;
  }
  output.close();
  if (!output) {
    error = "Cannot close " + temporary.string();
    return false;
  }
  if (!history_fault_gate(faults, HistoryFault::Close, temporary.string(), error)) {
    return false;
  }

  if (!history_fault_gate(faults, HistoryFault::Publish, path.string(), error)) {
    return false;
  }
  std::error_code code;
  std::filesystem::rename(temporary, path, code);
  if (code) {
    error = "Cannot replace " + path.string() + ": " + code.message();
    return false;
  }
  owner.published = true;
  return true;
}

// The largest recovery name this class looks for before giving up. It is far
// above any real number of broken files, so exhausting it means something is
// wrong rather than that the history has simply been corrupted often.
constexpr std::size_t kRecoveryCandidateLimit = 10000;

}  // namespace

std::string history_fault_error_text(int error) {
  if (error == 0) return "the operation was refused";
  return std::string{std::system_category().message(error)};
}

QueryHistory::QueryHistory(std::filesystem::path path,
                           const QueryHistoryFaultSeams* faults)
    : path_(std::move(path)), faults_(faults) {}

QueryHistory::~QueryHistory() {
  release_lock();
}

void QueryHistory::set_fault_seams(const QueryHistoryFaultSeams* faults) noexcept {
  faults_ = faults;
}

QueryHistory::LockScope::LockScope(QueryHistory& owner, bool shared) : owner_(owner) {
  held_ = owner_.acquire_lock(shared);
}

QueryHistory::LockScope::~LockScope() {
  // Every exit path, including an unwinding one, hands the lock back.
  owner_.release_lock();
}

bool QueryHistory::acquire_lock(bool shared) {
  const auto lock_path = std::filesystem::path{path_.string() + ".lock"};
  if (!lock_path.parent_path().empty()) {
    std::error_code code;
    std::filesystem::create_directories(lock_path.parent_path(), code);
  }
  std::string refusal;
  if (!history_fault_gate(faults_, HistoryFault::LockOpen, lock_path.string(), refusal)) {
    last_error_ = "Query history: " + refusal + " Nothing was written.";
    return false;
  }
  const int fd = ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
  if (fd < 0) {
    last_error_ = "Query history: cannot open the lock file " + lock_path.string() + ": " +
                  std::system_category().message(errno) + " Nothing was written.";
    return false;
  }
  // A refusal or an interruption here still has to give the descriptor back: a
  // leaked descriptor would keep the lock file open for the rest of the process.
  if (!history_fault_gate(faults_, HistoryFault::LockAcquire, lock_path.string(), refusal)) {
    ::close(fd);
    last_error_ = "Query history: " + refusal + " Nothing was written.";
    return false;
  }
  const int operation = shared ? LOCK_SH : LOCK_EX;
  if (::flock(fd, operation) != 0) {
    ::close(fd);
    last_error_ = "Query history: cannot lock " + lock_path.string() + ": " +
                  std::system_category().message(errno) + " Nothing was written.";
    return false;
  }
  lock_fd_ = fd;
  return true;
}

void QueryHistory::release_lock() noexcept {
  if (lock_fd_ < 0) return;
  ::flock(lock_fd_, LOCK_UN);
  ::close(lock_fd_);
  lock_fd_ = -1;
}

std::filesystem::path QueryHistory::default_path() {
  if (const char* home = std::getenv("HOME")) {
    return std::filesystem::path{home} / ".dbexplorer" / "history.json";
  }
  return std::filesystem::path{"history.json"};
}

bool QueryHistory::read_entries(std::vector<HistoryEntry>& entries, std::string& error,
                                Problem& problem) const {
  entries.clear();
  problem = Problem::None;
  std::error_code code;
  if (!std::filesystem::exists(path_, code)) return true;  // no file yet is not a failure
  std::ifstream input(path_);
  if (!input.is_open()) {
    // Permission problems and the like are not "no history": overwriting such a
    // file would destroy data the process was never allowed to see, so it is
    // reported and the file is left where it is.
    error = "the history file " + path_.string() + " exists but cannot be opened for reading";
    problem = Problem::Unreadable;
    return false;
  }

  nlohmann::json document;
  try {
    input >> document;
  } catch (const nlohmann::json::exception& failure) {
    error = std::string{"the history file is not valid JSON: "} + failure.what();
    problem = Problem::Unparseable;
    return false;
  }
  if (!document.is_array()) {
    error = "the history file does not contain a list of statements";
    problem = Problem::Unparseable;
    return false;
  }

  for (const auto& item : document) {
    if (!item.is_object()) continue;
    HistoryEntry entry;
    if (item.contains("sql") && item["sql"].is_string()) entry.sql = item["sql"].get<std::string>();
    if (item.contains("timestamp") && item["timestamp"].is_string()) {
      entry.timestamp = item["timestamp"].get<std::string>();
    }
    if (!entry.sql.empty()) entries.push_back(std::move(entry));
  }
  return true;
}

// The next `<path>.corrupt-N` that does not exist yet, so recovering a second
// broken file never replaces the first recovery copy. The search does not stop at
// a round thousand: occupying the first thousand names is an obstacle to work
// around, not a reason to overwrite the unrecovered original.
bool QueryHistory::quarantine_unusable_file(DiskState& state) {
  std::error_code code;
  if (!std::filesystem::exists(path_, code)) return true;  // nothing to recover

  std::uintmax_t original_size = 0;
  {
    std::ifstream input{path_, std::ios::binary};
    if (input) {
      input.seekg(0, std::ios::end);
      original_size = static_cast<std::uintmax_t>(input.tellg());
    }
  }

  for (std::size_t attempt = 1; attempt <= kRecoveryCandidateLimit; ++attempt) {
    const auto candidate = std::filesystem::path{path_.string() + ".corrupt-" +
                                                 std::to_string(attempt)};
    if (std::filesystem::exists(candidate, code)) continue;
    // A refusal here is a refusal, not a taken name: trying the next one would
    // hide the fact that the recovery copy could not be made at all.
    if (!history_fault_gate(faults_, HistoryFault::RecoveryRename, candidate.string(),
                            state.recovery_failure)) {
      return false;
    }
    std::filesystem::rename(path_, candidate, code);
    if (code) {
      state.recovery_failure = "renaming " + path_.string() + " to " + candidate.string() +
                               " failed: " + code.message();
      return false;
    }
    // The copy is only a recovery copy if it is really there with the same bytes.
    std::error_code check;
    if (!std::filesystem::exists(candidate, check)) {
      state.recovery_failure = candidate.string() + " does not exist after the rename";
      return false;
    }
    const auto size = std::filesystem::file_size(candidate, check);
    if (check || (original_size != 0 && size != original_size)) {
      state.recovery_failure = candidate.string() + " does not hold the recovered bytes";
      return false;
    }
    state.recovered = true;
    state.recovered_path = candidate.string();
    return true;
  }
  state.recovery_failure = "no free recovery name was found after " +
                           std::to_string(kRecoveryCandidateLimit) + " candidates";
  return false;
}

QueryHistory::DiskState QueryHistory::read_and_validate() {
  DiskState state;
  const bool read_ok = read_entries(state.entries, state.error, state.problem);
  if (read_ok) return state;
  if (state.problem == Problem::Unparseable) {
    // Validate/recover: the unusable file is moved aside before anything new is
    // written over its name. A file that cannot be moved is left untouched and
    // the caller must refuse to publish.
    if (quarantine_unusable_file(state)) {
      recovery_notice_ = "Query history: " + state.error +
                         " The previous file was moved aside as " + state.recovered_path + ".";
      // The original is gone, so it contributes no statements.
      state.entries.clear();
    }
    return state;
  }
  return state;
}

void QueryHistory::merge(std::vector<HistoryEntry> other) {
  for (const auto& incoming : other) {
    const auto existing =
        std::find_if(entries_.begin(), entries_.end(),
                     [&](const HistoryEntry& entry) { return entry.sql == incoming.sql; });
    if (existing == entries_.end()) {
      entries_.push_back(incoming);
      continue;
    }
    // The later timestamp wins, so a statement run again in this instance stays
    // the most recent one.
    if (incoming.timestamp > existing->timestamp) {
      // Move the statement to the end so the newest is last; the copy is made
      // before erasing, because erasing invalidates `existing`.
      const HistoryEntry replacement = incoming;
      entries_.erase(existing);
      entries_.push_back(replacement);
    }
  }
  if (entries_.size() > kMaxEntries) {
    entries_.erase(entries_.begin(), entries_.end() - static_cast<std::size_t>(kMaxEntries));
  }
}

void QueryHistory::report_refusal(const std::string& reason) {
  std::string message = "Query history: " + reason;
  if (!recovery_notice_.empty()) message += " " + recovery_notice_;
  last_error_ = std::move(message);
}

void QueryHistory::report_success() {
  // A recovery notice is not a transient error: it survives the next successful
  // write, so the user keeps knowing where the old file went.
  last_error_ = recovery_notice_;
}

void QueryHistory::remember(const HistoryEntry& entry) {
  // Collapse repeated statements: the most recent occurrence wins, and the
  // statement just run is the most recent one, so it goes last.
  entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
                                [&](const HistoryEntry& existing) {
                                  return existing.sql == entry.sql;
                                }),
                 entries_.end());
  entries_.push_back(entry);
  if (entries_.size() > static_cast<std::size_t>(kMaxEntries)) {
    entries_.erase(entries_.begin(), entries_.end() - static_cast<std::size_t>(kMaxEntries));
  }
}

bool QueryHistory::persist_cycle(const HistoryEntry* pending) {
  // The statement of this call. It is kept in memory whatever the cycle does, so
  // a refused publication never loses a session statement; it is applied *after*
  // the disk merge so the newest statement stays last.
  auto keep_pending = [&]() {
    if (pending != nullptr) remember(*pending);
  };

  // One cycle, one lock. The scope releases it on every exit path, including an
  // exception thrown while writing, and no publication happens without it.
  LockScope lock{*this, false};
  if (!lock.held()) {
    // `acquire_lock()` already recorded why; keep that text and do not publish.
    keep_pending();
    if (last_error_.empty()) report_refusal("the history file could not be locked");
    return false;
  }

  std::string failure;
  try {
    const DiskState disk = read_and_validate();
    if (disk.problem == Problem::Unreadable) {
      // Nothing may replace a file this process was never allowed to read.
      keep_pending();
      report_refusal(disk.error + "; it was left untouched, so nothing was written");
      return false;
    }
    if (disk.problem == Problem::Unparseable && !disk.recovered) {
      keep_pending();
      report_refusal(disk.error + "; " + disk.recovery_failure +
                     "; the unrecovered file was left untouched, so nothing was written");
      return false;
    }
    if (disk.problem == Problem::None || disk.recovered) merge(disk.entries);
    keep_pending();

    std::string text;
    nlohmann::json document = nlohmann::json::array();
    for (const auto& entry : entries_) {
      document.push_back({{"sql", entry.sql}, {"timestamp", entry.timestamp}});
    }
    text = document.dump(2) + "\n";

    std::error_code code;
    if (!path_.parent_path().empty()) {
      std::filesystem::create_directories(path_.parent_path(), code);
    }
    if (!write_document(path_, text, faults_, failure)) {
      report_refusal(failure + "; the history is not saved and the statements of this session "
                             "are kept in memory only");
      return false;
    }
  } catch (const std::exception& thrown) {
    // An interrupted write publishes nothing and hands the lock back through the
    // scope above; the statement stays in memory.
    keep_pending();
    report_refusal(std::string{"the write was interrupted: "} + thrown.what() +
                   "; the history is not saved and the statements of this session are kept in "
                   "memory only");
    return false;
  }
  report_success();
  return true;
}

bool QueryHistory::save() {
  return persist_cycle();
}

bool QueryHistory::merge_from_disk() {
  LockScope lock{*this, false};
  if (!lock.held()) {
    if (last_error_.empty()) report_refusal("the history file could not be locked");
    return false;
  }
  const DiskState disk = read_and_validate();
  report_success();
  if (disk.problem != Problem::None && !disk.recovered) {
    report_refusal(disk.error + "; it was left as it is");
    return false;
  }
  merge(disk.entries);
  return true;
}

bool QueryHistory::append(const std::string& sql) {
  const std::string trimmed = trim_whitespace(sql);
  if (trimmed.empty()) return true;
  // One locked read-merge-write: the disk is read and validated inside the cycle,
  // under the same lock that guards the write.
  const HistoryEntry entry{trimmed, current_timestamp()};
  return persist_cycle(&entry);
}

void QueryHistory::load() {
  entries_.clear();
  LockScope lock{*this, true};
  const DiskState disk = read_and_validate();
  if (disk.problem != Problem::None && !disk.recovered) {
    // A quarantined file already left its notice in `recovery_notice_`.
    std::string message = "Query history: " + disk.error;
    message += disk.problem == Problem::Unparseable
                   ? " and it could not be moved aside; it was left untouched."
                   : ". It was left untouched.";
    last_error_ = std::move(message);
    return;
  }
  report_success();
  entries_ = std::move(disk.entries);
  if (entries_.size() > static_cast<std::size_t>(kMaxEntries)) {
    entries_.erase(entries_.begin(), entries_.end() - static_cast<std::size_t>(kMaxEntries));
  }
}

}  // namespace dbexplorer::services
