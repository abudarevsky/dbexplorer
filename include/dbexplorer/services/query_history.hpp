#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

#include "dbexplorer/services/history_faults.hpp"

namespace dbexplorer::services {

// One entry of the query history, persisted as JSON so it survives restarts.
struct HistoryEntry {
  std::string sql;
  std::string timestamp;  // ISO-8601, local time
};

// Query history stored in a JSON file (default: ~/.dbexplorer/history.json).
//
// Several instances of the application can share one history file. A rename is
// atomic, so a crash cannot leave a half-written file, but it does not stop two
// instances that read, then write, from losing one of them: the second rename
// simply replaces the first. Every persistence cycle therefore holds an
// exclusive lock on `<path>.lock` for its whole duration (`flock`, so it works
// between processes on one machine), and a shared lock guards a plain load.
//
// **Every public write is one fail-closed cycle.** `save()` and `append()` both
// run locked read -> merge -> validate/recover -> write, and nothing is
// published unless the lock was taken *and* the disk state was usable:
//
//   - the lock could not be taken: nothing is written;
//   - the file cannot be read (permissions, I/O): it is left exactly where it is
//     and nothing is written over it;
//   - the file cannot be parsed: it is moved aside to a fresh
//     `<path>.corrupt-N`, where N grows so an earlier recovery copy is never
//     replaced, and only then is the new document written;
//   - the file could not be moved aside (no free recovery name, refused
//     rename): the original is preserved and nothing is written.
//
// A refused cycle never loses the statements of the session: the entries stay in
// `entries()` and the reason is reported through `last_error()`.
//
// The lock is released on every exit path, including one that unwinds: the
// cycle holds it through an RAII scope, so an exception thrown while writing
// cannot leave the file locked or half-published.
class QueryHistory {
 public:
  // `faults` is opt-in test-only injection (see history_faults.hpp); production
  // leaves it null. When given, it must outlive this object.
  explicit QueryHistory(std::filesystem::path path,
                        const QueryHistoryFaultSeams* faults = nullptr);

  ~QueryHistory();

  QueryHistory(const QueryHistory&) = delete;
  QueryHistory& operator=(const QueryHistory&) = delete;

  // Installs or clears (`nullptr`) the fault seams after construction.
  void set_fault_seams(const QueryHistoryFaultSeams* faults) noexcept;

  // Loads the history file if it exists, under a shared lock. A file that cannot
  // be read or parsed is moved aside to a fresh `<path>.corrupt-N` so earlier
  // recovery copies survive, and the failure is reported through `last_error()`.
  // A missing file is not a failure; an unreadable one is.
  void load();

  // Stores the history file through the one locked cycle: it reads what is on
  // disk first, so a statement another instance wrote is merged in instead of
  // being overwritten, and it validates and recovers the disk state before
  // publishing anything. Returns false and records `last_error()` when the cycle
  // refused to publish; a failed save never prevents database use.
  bool save();

  // Reads the disk state under the exclusive lock, recovers an unusable file and
  // merges what it finds into `entries()`. Publishing nothing. The public writes
  // do not call it: they run the same steps inside their own cycle, which is
  // what keeps read and write under one lock.
  bool merge_from_disk();

  // Adds a statement (most recent last) and persists it through the same locked
  // cycle as `save()`. Duplicate entries and empty statements are skipped, and
  // at most `kMaxEntries` are kept. The statement is kept in memory even when
  // the cycle refuses to publish, so no session statement is lost; the return
  // value says whether it reached the disk, and `last_error()` says why not.
  bool append(const std::string& sql);

  // Text of the most recent load/save problem, empty when everything worked.
  // A recovery notice survives later successful writes: the user who had a file
  // moved aside keeps being told where the old copy went.
  [[nodiscard]] const std::string& last_error() const noexcept { return last_error_; }

  [[nodiscard]] const std::vector<HistoryEntry>& entries() const noexcept { return entries_; }
  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

  // True when the most recent cycle moved an unusable file to a recovery copy.
  [[nodiscard]] bool recovered_this_session() const noexcept { return !recovery_notice_.empty(); }

  static constexpr std::size_t kMaxEntries = 200;

  // Default location used by the application.
  [[nodiscard]] static std::filesystem::path default_path();

 private:
  // Why a history file could not be used.
  enum class Problem { None, Unreadable, Unparseable };

  // Holds the file lock for one cycle and releases it on every exit path,
  // including an exception. A failed acquisition is reported by `acquire_lock()`
  // through `last_error()`; it never leaves a descriptor behind.
  class LockScope {
   public:
    explicit LockScope(QueryHistory& owner, bool shared = false);
    ~LockScope();
    LockScope(const LockScope&) = delete;
    LockScope& operator=(const LockScope&) = delete;

    [[nodiscard]] bool held() const noexcept { return held_; }

   private:
    QueryHistory& owner_;
    bool held_ = false;
  };

  // What one locked cycle found on disk and did about it.
  struct DiskState {
    std::vector<HistoryEntry> entries;
    std::string error;      // why the file could not be used
    Problem problem = Problem::None;
    bool recovered = false;           // an unusable file was moved aside
    std::string recovered_path;       // where it went
    std::string recovery_failure;     // why it could not be moved aside
  };

  // Reads the file into `entries`. A missing file is success with no entries.
  // `Unreadable` means the file is there but cannot be opened, so it must be left
  // exactly where it is; `Unparseable` means it could be read but is not the
  // history we write, so it can be moved aside for recovery.
  bool read_entries(std::vector<HistoryEntry>& entries, std::string& error,
                    Problem& problem) const;

  // Reads and validates the disk state, recovering an unusable file. The caller
  // holds the lock. Never publishes anything.
  DiskState read_and_validate();

  // Adds `entry` to the in-memory list: the newest occurrence of a repeated
  // statement wins and the list stays capped.
  void remember(const HistoryEntry& entry);

  // The one persistence path behind every public write: locked read -> merge ->
  // validate/recover -> write. Publishes only when the lock was taken and the
  // disk state was usable, and sets `last_error()` either way. `pending` is the
  // statement of this call: it is merged after whatever was on disk and kept in
  // memory even when nothing is published.
  bool persist_cycle(const HistoryEntry* pending = nullptr);

  // Moves an unusable file aside to the next free `<path>.corrupt-N` and checks
  // that the copy really is there. Returns false, with the reason, when the
  // original could not be moved: the caller must then leave it alone.
  bool quarantine_unusable_file(DiskState& state);

  // Records the reason a cycle published nothing, keeping any recovery notice.
  void report_refusal(const std::string& reason);
  // Sets `last_error()` after a cycle that published: the recovery notice, or
  // nothing at all.
  void report_success();
  void merge(std::vector<HistoryEntry> other);

  // Takes the lock file lock. `shared` allows concurrent readers only. Records
  // the reason and returns false rather than pretending to hold the lock.
  bool acquire_lock(bool shared);
  void release_lock() noexcept;

  std::filesystem::path path_;
  const QueryHistoryFaultSeams* faults_ = nullptr;
  std::vector<HistoryEntry> entries_;
  std::string last_error_;
  // Where an unusable file was moved during this session. It is not cleared by a
  // later successful write, so the recovery notice cannot disappear.
  std::string recovery_notice_;
  int lock_fd_ = -1;
};

}  // namespace dbexplorer::services
