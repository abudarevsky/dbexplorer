#pragma once

#include <cstddef>
#include <memory>
#include <functional>
#include <filesystem>
#include <string>
#include <vector>

#include "dbexplorer/database/database.hpp"
#include "dbexplorer/services/cancellation.hpp"
#include "dbexplorer/services/export_options.hpp"
#include "dbexplorer/services/table_data_service.hpp"

namespace dbexplorer::services {

// Outcome of an export or import operation.
struct TransferResult {
  std::filesystem::path path;
  // For an export: rows written. For an import: rows committed, which is zero
  // whenever the import failed, because an import is all-or-nothing.
  std::size_t rows = 0;
  // For an import: rows handed to the database before the outcome was known.
  // Keeping attempted and committed apart is what makes a partial import
  // visible instead of looking like success.
  std::size_t rows_attempted = 0;
  // Problems that were reported to the user; empty means success.
  std::vector<std::string> warnings;
  // Set when and only when the target was refused because an ordinary file is
  // already there and no overwrite was authorized. It is a question for the
  // user, not a failure, and the caller decides from this field instead of
  // reading the warning text. A protected target (the open database, a sidecar,
  // a protected path, an unwritable directory) never sets it: no confirmation
  // could make those safe.
  bool overwrite_requested = false;
  // Which kind of refusal happened, so the caller can present a hard refusal as
  // a hard refusal. `TargetRefusal::None` means nothing was refused.
  TargetRefusal refusal = TargetRefusal::None;
  // True once the target holds the new content. Independent of `failed()`: an
  // export can be published *and* still have something to report.
  bool published = false;
  // True when a temporary file this operation owned could not be removed.
  bool cleanup_failed = false;
  // The exact path of that temporary, when `cleanup_failed` is set. Reporting it
  // is the difference between "a file was left behind" and a promise that the
  // directory is clean.
  std::filesystem::path retained_temporary;
  // Why the removal was refused, when it was.
  std::string cleanup_error;
  // True when the operation stopped because a cancellation token was set. It is
  // a separate fact from failure: a cancelled import commits nothing, and a
  // cancelled export publishes nothing — the target keeps its previous content.
  // A caller must read it together with `published`: the two cannot both describe
  // a file, and only `cancelled` means nothing became visible.
  bool cancelled = false;
  // Set when an export published its file and a cancellation arrived too late to
  // be honoured: `published` stays true and `cancelled` stays false, because
  // `cancelled` promises nothing was published. Mirrors
  // `cancelled_after_commit` on the import side; a caller that reads only the
  // worker's cancellation flag would tell the user nothing was published about a
  // file that is there.
  bool cancelled_after_publish = false;
  // Set when an import did commit and a cancellation arrived too late to be
  // rolled back: `rows` are in the database and `cancelled` stays false, because
  // `cancelled` promises nothing was committed. A caller that reads only the
  // worker's cancellation flag confuses the two and tells the user that a
  // committed import was undone.
  bool cancelled_after_commit = false;
  [[nodiscard]] bool failed() const { return !warnings.empty() || cancelled; }
};

// How a CSV import treats its input.
struct CsvImportOptions {
  // An empty CSV field is NULL by default: that is what the export writes for
  // NULL, so an export/import round trip is lossless. Set AsEmptyText to import
  // empty fields as empty strings instead.
  enum class EmptyField { AsNull, AsEmptyText };
  EmptyField empty_field = EmptyField::AsNull;

  // Fields are always bound as text and SQLite applies the declared column
  // affinity; nothing is inferred here, so "007", "1-2" and huge integers keep
  // their exact spelling in TEXT columns and follow SQLite rules elsewhere.
  //
  // Header columns must name existing table columns. Unknown or duplicated
  // names are rejected rather than guessed at, because dropping a column used
  // to shift every remaining value into the wrong place.
  bool allow_missing_columns = false;

  std::size_t max_record_bytes = 8u * 1024u * 1024u;
  std::size_t max_field_bytes = 1u * 1024u * 1024u;

  // Checked between records. Setting it stops the import, which then rolls the
  // whole file back instead of leaving a partial table behind.
  std::shared_ptr<CancellationToken> cancellation = make_cancellation_token();

  // Called after every record the import inserted, with the number attempted so
  // far. It runs on the importing thread and may not throw. Cancelling from
  // inside it stops the import at a known row instead of at a timing guess.
  std::function<void(std::size_t rows_attempted)> on_progress;

  // Opt-in fault injection for the failure paths (see transfer_faults.hpp).
  // Never installed by the application; it stays null in production.
  const TransferFaultSeams* faults = nullptr;
};

// CSV / JSON export and CSV import.
//
// CSV is parsed and generated by this class (RFC 4180 quoting rules), JSON is
// produced with nlohmann/json. Whole tables are exported page by page so a
// large table never lands in memory at once.
class ExportService {
 public:
  explicit ExportService(database::Database& database) : database_(database) {}

  // Writes a result page (as produced by the data viewer or the SQL editor) to
  // a CSV or JSON file. Cancellation is checked before the first row, between
  // rows and once more at the last reversible point before publication.
  //
  // Fidelity, stated instead of implied:
  //  - CSV has no type information: NULL and the empty string are both written
  //    as an empty field, BLOBs are written as the SQLite literal `x'<hex>'`
  //    and REALs at shortest round-trip precision. Reading such a file back
  //    needs those rules; a plain CSV reader will not reproduce the types.
  //  - JSON keeps types: NULL is null, BLOBs are `{"$dbexplorer_blob_hex": "<hex>"}`
  //    (reversible), REALs are written at round-trip precision. Duplicate column
  //    names are refused rather than silently collapsing into one key.
  //
  // The file is written to a temporary sibling that is created exclusively (an
  // existing file is never truncated), flushed and closed successfully, and only
  // then published. Publication re-checks the target and, without overwrite
  // permission, refuses to replace a file that appeared during the export.
  [[nodiscard]] TransferResult write_csv(const services::PageResult& page,
                                         const std::filesystem::path& target,
                                         const ExportOptions& options = {}) const;
  [[nodiscard]] TransferResult write_json(const services::PageResult& page,
                                          const std::filesystem::path& target,
                                          const ExportOptions& options = {}) const;

  // Streams an entire table into a CSV file. The table is scanned once inside a
  // read transaction (one consistent snapshot, no COUNT(*) and no schema lookup
  // per chunk) and rows are written as they are read, so memory stays bounded.
  [[nodiscard]] TransferResult table_to_csv(const std::string& table,
                                            const std::filesystem::path& target,
                                            long long max_rows = 0,
                                            const ExportOptions& options = {}) const;

  // Imports a CSV file into an existing table, all-or-nothing.
  //
  // The header row names the target columns and may list them in any order;
  // unknown or duplicated names are rejected before anything is written. Fields
  // are bound as text so SQLite's own affinity rules apply. Any parse, width,
  // constraint, read or commit failure rolls the whole file back: either every
  // record is imported or none is.
  [[nodiscard]] TransferResult csv_to_table(const std::string& table,
                                            const std::filesystem::path& source,
                                            const CsvImportOptions& options = {}) const;

 private:
  database::Database& database_;
};

// One sentence describing what a finished transfer actually did, built from the
// outcome fields rather than from warning text: it says whether the target was
// published, and when a temporary had to stay behind it names that exact file
// instead of claiming the directory is clean.
[[nodiscard]] std::string describe_transfer_outcome(const TransferResult& result);

// Exposed for tests and reuse: splits one CSV line into fields.
[[nodiscard]] std::vector<std::string> parse_csv_line(std::string_view line);

}  // namespace dbexplorer::services
