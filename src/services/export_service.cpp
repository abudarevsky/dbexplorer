#include "dbexplorer/services/export_service.hpp"

#include "dbexplorer/services/csv_record.hpp"
#include "dbexplorer/services/export_options.hpp"

#include <sys/types.h>
#include <unistd.h>

#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fcntl.h>
#include <optional>
#include <sys/stat.h>

#include <cerrno>
#include <cstdio>
#include <fstream>
#include <system_error>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "dbexplorer/database/database_error.hpp"
#include "dbexplorer/database/transaction.hpp"
#include "dbexplorer/services/schema_service.hpp"
#include "dbexplorer/database/row_cursor.hpp"

namespace dbexplorer::services {

std::vector<std::string> parse_csv_line(std::string_view line) {
  // One parser for the whole project: the record reader defines what a field
  // is, so this convenience wrapper cannot drift from it.
  std::istringstream input{std::string{line}};
  CsvRecordReader reader{input};
  CsvRecord record;
  if (!reader.next(record)) return {};
  return std::move(record.fields);
}

namespace {

// Quotes a CSV field when it contains a comma, quote, newline or CR.
std::string csv_field(const std::string& value, bool is_null) {
  if (is_null) return {};
  const bool needs_quotes =
      value.find_first_of(",\"\n\r") != std::string::npos;
  if (!needs_quotes) return value;
  std::string out = "\"";
  for (const char c : value) {
    // An embedded quote becomes a doubled quote; the character itself is not
    // appended again.
    if (c == '"') {
      out += "\"\"";
    } else {
      out += c;
    }
  }
  out += '"';
  return out;
}

// The one place an export reads its cancellation token, so the three export
// paths cannot drift apart on what "cancelled" means. Every export checks it
// before the first row, between rows, and once more at the last reversible point
// before publication -- the point where a stop is still a stop and not a lie.
bool cancellation_requested(const ExportOptions& options) {
  return options.cancellation != nullptr && options.cancellation->cancelled();
}

}  // namespace

namespace {

// Shortest representation that reads back as the same double.
std::string format_double(double value) {
  if (!std::isfinite(value)) return value == value ? (value > 0 ? "inf" : "-inf") : "nan";
  char buffer[64] = {};
  const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
  return std::string{buffer, static_cast<std::size_t>(result.ptr - buffer)};
}

// True when `text` is well formed UTF-8. JSON text must be, and a TEXT column can
// hold anything SQLite stored, so this is checked before serialising rather than
// discovered by the library halfway through a dump.
bool is_valid_utf8(std::string_view text) noexcept {
  const std::size_t size = text.size();
  std::size_t i = 0;
  while (i < size) {
    const unsigned char lead = static_cast<unsigned char>(text[i]);
    if (lead < 0x80) {
      ++i;
      continue;
    }
    std::size_t extra = 0;
    if ((lead & 0xE0) == 0xC0) {
      extra = 1;
      if (lead < 0xC2) return false;  // over long encoding of an ASCII byte
    } else if ((lead & 0xF0) == 0xE0) {
      extra = 2;
    } else if ((lead & 0xF8) == 0xF0) {
      extra = 3;
      if (lead > 0xF4) return false;  // beyond U+10FFFF
    } else {
      return false;  // a continuation byte where a lead byte belongs
    }
    if (i + extra >= size) return false;  // truncated sequence
    for (std::size_t k = 1; k <= extra; ++k) {
      const unsigned char c = static_cast<unsigned char>(text[i + k]);
      if ((c & 0xC0) != 0x80) return false;
    }
    const unsigned char second = static_cast<unsigned char>(text[i + 1]);
    if (extra == 2) {
      // No over long 3-byte forms and no UTF-16 surrogates.
      if ((lead == 0xE0 && second < 0xA0) || (lead == 0xED && second > 0x9F) || lead > 0xEF) {
        return false;
      }
    }
    if (extra == 3 && ((lead == 0xF0 && second < 0x90) || (lead == 0xF4 && second > 0x8F))) {
      return false;
    }
    i += extra + 1;
  }
  return true;
}

std::string to_hex(const std::vector<std::uint8_t>& blob) {
  static const char* kDigits = "0123456789abcdef";
  std::string out;
  out.reserve(blob.size() * 2);
  for (const std::uint8_t byte : blob) {
    out.push_back(kDigits[byte >> 4]);
    out.push_back(kDigits[byte & 0x0F]);
  }
  return out;
}

// The CSV cell form, following the fidelity rules documented on the API:
// NULL and empty text are both empty fields, BLOBs become the SQLite literal
// `x'<hex>'`, REALs round-trip exactly.
std::string csv_cell(const database::SqlValue& value) {
  switch (value.type()) {
    case database::SqlType::Null:
      return {};
    case database::SqlType::Integer:
      return std::to_string(std::get<std::int64_t>(value.storage()));
    case database::SqlType::Real:
      return format_double(std::get<double>(value.storage()));
    case database::SqlType::Blob:
      return "x'" + to_hex(value.as_blob()) + "'";
    case database::SqlType::Text:
      break;
  }
  return std::get<std::string>(value.storage());
}

}  // namespace

namespace {

// The rules the temporary file is published under, taken from the caller's
// options: the same protections as the pre-export check, applied again at the
// moment the file becomes visible.
PublicationPolicy publication_policy(const ExportOptions& options,
                                     const std::filesystem::path& database) {
  ExportOptions guard_options;
  guard_options.protect_database_files = options.protect_database_files;
  guard_options.protected_paths = options.protected_paths;
  return PublicationPolicy{
      .overwrite_existing = options.overwrite_existing,
      .forbidden = export_guard_paths(database, guard_options),
      .faults = options.faults,
  };
}

// The text of one record. A record whose only field is empty is quoted: an
// unquoted empty line is not a record, and skipping it would silently lose the
// row on the way back in.
std::string csv_record_line(const std::vector<std::string>& fields) {
  std::string text;
  for (std::size_t i = 0; i < fields.size(); ++i) {
    if (i > 0) text += ',';
    text += fields[i];
  }
  if (fields.size() == 1 && fields[0].empty()) text = "\"\"";
  text += '\n';
  return text;
}

// What the removal of an owned temporary ended up doing.
//
// Removal can be refused by the operating system. When it is, the caller has to
// say so and name the file that stayed behind: claiming a clean directory would
// be false, and the retained path is the only thing that lets the user (or a
// later run) clean it up.
struct CleanupReport {
  bool failed = false;
  std::string error;
  std::filesystem::path retained;
};

// Where `finish()` got to. Kept separate from the warning text so a caller can
// tell "nothing was written" from "it was written, and something stayed behind".
enum class FinishStatus {
  Published,
  PublishedWithCleanupError,
  // Cancellation was requested at the last reversible point: the temporary was
  // removed and the target was never touched. Stated separately from a failure
  // so a cancelled export is never reported as a broken one.
  Cancelled,
  NotPublished,
};

// Writes through a temporary sibling and only then publishes the file into
// place, so a write, flush or close failure cannot destroy or half-write the
// target.
//
// Ownership: from the moment `open()` creates the temporary, the writer owns
// that file. Every path out of this class — success, failure, cancellation,
// destructor — either removes it or records in `cleanup()` that removal was
// refused, with the exact path.
class AtomicOutput {
 public:
  AtomicOutput(std::filesystem::path target, const TransferFaultSeams* faults)
      : target_(std::move(target)), faults_(faults) {}
  // A writer that never opened anything. Used to report a cancellation that
  // stopped an export before the filesystem was touched: there is no temporary
  // to clean up, and the report is built the same way as on every other path.
  AtomicOutput() : faults_(nullptr) {}
  AtomicOutput(const AtomicOutput&) = delete;
  AtomicOutput& operator=(const AtomicOutput&) = delete;
  ~AtomicOutput() {
    close_stream();
    if (!committed_) remove_temporary();
  }

  // Creates the temporary file exclusively: a name that already exists is never
  // truncated, so a leftover or pre-created file cannot be destroyed.
  // Returns false and sets `message` when the target could not be prepared.
  bool open(std::string& message) {
    std::error_code code;
    const auto parent = target_.parent_path();
    if (!parent.empty()) std::filesystem::create_directories(parent, code);
    for (int attempt = 0; attempt < 16; ++attempt) {
      temporary_ = target_;
      temporary_ += ".dbexplorer-tmp-" + std::to_string(pid()) + "-" +
                    std::to_string(counter()) + "-" + std::to_string(attempt);
      int fault_error = 0;
      if (transfer_fault_refused(faults_, TransferFault::OpenTemporary, temporary_.string(),
                                 fault_error)) {
        message = "Cannot create " + temporary_.string() + " for writing: " +
                  fault_error_text(fault_error);
        temporary_.clear();
        return false;
      }
      const int fd = ::open(temporary_.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
      if (fd < 0) {
        if (errno == EEXIST) continue;  // name taken: try the next one
        message = "Cannot create " + temporary_.string() + " for writing: " +
                  std::string{std::system_category().message(errno)};
        temporary_.clear();
        return false;
      }
      // The file exists now and is owned here. Anything that goes wrong between
      // this point and publication must not leave it behind.
      int attach_error = 0;
      FILE* attached = nullptr;
      if (transfer_fault_refused(faults_, TransferFault::AttachStream, temporary_.string(),
                                 attach_error)) {
        ::close(fd);
        message = "Cannot write to " + temporary_.string() + ": " +
                  fault_error_text(attach_error);
        remove_temporary();
        return false;
      }
      attached = fdopen(fd, "wb");
      if (attached == nullptr) {
        // The descriptor is closed *and* the file it pointed at is removed: the
        // old code closed the descriptor and left an orphan temporary behind.
        ::close(fd);
        message = "Cannot write to " + temporary_.string() + ": " +
                  std::string{std::system_category().message(errno != 0 ? errno : ENOSYS)};
        remove_temporary();
        return false;
      }
      stream_.reset(attached);
      return true;
    }
    message = "Cannot create a temporary file next to " + target_.string();
    temporary_.clear();
    return false;
  }

  // Writes and flushes, reporting the stream state instead of assuming success.
  // On any failure the descriptor is closed and the temporary is removed.
  bool write(const std::string& text, std::string& message) {
    if (text.empty()) return true;
    int fault_error = 0;
    if (transfer_fault_refused(faults_, TransferFault::Write, temporary_.string(),
                               fault_error)) {
      message = "Writing " + temporary_.filename().string() + " failed: " +
                fault_error_text(fault_error);
      abandon_temporary();
      return false;
    }
    if (std::fwrite(text.data(), 1, text.size(), stream_.get()) != text.size()) {
      message = "Writing " + temporary_.filename().string() + " failed: " +
                std::string{std::system_category().message(errno != 0 ? errno : ENOSPC)};
      abandon_temporary();
      return false;
    }
    std::fflush(stream_.get());
    if (std::ferror(stream_.get()) != 0) {
      message = "Flushing " + temporary_.filename().string() + " failed: " +
                std::string{std::system_category().message(errno != 0 ? errno : EIO)};
      abandon_temporary();
      return false;
    }
    return true;
  }

  // Flushes, closes and only then publishes, re-checking the target at this
  // boundary: an export can take a long time, and whatever appears in the
  // meantime has not been confirmed by anybody.
  // `before_publish` is checked once, after the stream is closed and before the
  // publication step, which is the last point where stopping is still reversible.
  FinishStatus finish(const PublicationPolicy& policy,
                      std::string& message,
                      const std::function<bool()>& before_publish = {}) {
    int fault_error = 0;
    if (transfer_fault_refused(faults_, TransferFault::Flush, temporary_.string(),
                               fault_error)) {
      message = "Flushing " + temporary_.filename().string() + " failed: " +
                fault_error_text(fault_error);
      abandon_temporary();
      return FinishStatus::NotPublished;
    }
    std::fflush(stream_.get());
    const bool flush_failed = std::ferror(stream_.get()) != 0;
    if (transfer_fault_refused(faults_, TransferFault::Close, temporary_.string(),
                               fault_error)) {
      // The descriptor really is closed here; only the outcome is reported as
      // refused, which is what an EIO from close() would mean.
      std::fclose(stream_.get());
      stream_.release();
      message = "Closing " + temporary_.filename().string() + " failed: " +
                fault_error_text(fault_error);
      abandon_temporary();
      return FinishStatus::NotPublished;
    }
    const bool closed = std::fclose(stream_.get()) == 0;
    // The descriptor is gone either way; the deleter must not touch it again.
    stream_.release();
    if (!closed || flush_failed) {
      message = "Closing " + temporary_.filename().string() + " failed: " +
                std::string{std::system_category().message(errno != 0 ? errno : EIO)};
      abandon_temporary();
      return FinishStatus::NotPublished;
    }

    // The last reversible point. Everything below this line makes the output
    // visible, so a cancellation that was requested while the export was running
    // is honoured here: the temporary is removed and the target keeps whatever it
    // had, instead of becoming a file that looks complete.
    if (before_publish && before_publish()) {
      abandon_temporary();
      message = "Export cancelled before publication";
      return FinishStatus::Cancelled;
    }

    const auto publication = publish_output(temporary_, target_, policy);
    if (publication.published()) {
      committed_ = true;
      if (publication.outcome == PublicationOutcome::Published) return FinishStatus::Published;
      // The target holds the finished export and one temporary could not be
      // removed. That is a published output with a cleanup error, never "nothing
      // was written", and the published file is left exactly as it is.
      message = publication.message;
      cleanup_.failed = true;
      cleanup_.error = publication.cleanup_error;
      cleanup_.retained = publication.retained_temporary;
      return FinishStatus::PublishedWithCleanupError;
    }
    // Refused or failed: nothing is visible at the target, so the temporary this
    // writer owns is removed unless the operating system refuses that too.
    message = publication.message;
    remove_temporary();
    return FinishStatus::NotPublished;
  }

  // Gives up on the temporary without publishing: the descriptor is closed and
  // the file removed, and a refused removal is reported exactly like on every
  // other path. Used by cancellation, where the target must keep its old content.
  void discard() { abandon_temporary(); }

  // What removing the owned temporary ended up doing.
  [[nodiscard]] const CleanupReport& cleanup() const noexcept { return cleanup_; }

 private:
  static unsigned counter() {
    static std::atomic<unsigned> value{0};
    return ++value;
  }

  static unsigned long long pid() {
    return static_cast<unsigned long long>(::getpid());
  }

  // Closes the stream and forgets it, so no descriptor survives a failure path.
  void close_stream() {
    if (!stream_) return;
    auto* file = stream_.get();
    stream_.release();
    std::fclose(file);
  }

  // A failed write/flush/close: close the descriptor and then remove the file.
  void abandon_temporary() {
    close_stream();
    remove_temporary();
  }

  void remove_temporary() {
    if (temporary_.empty()) return;
    const auto path = temporary_;
    int fault_error = 0;
    std::error_code code;
    if (transfer_fault_refused(faults_, TransferFault::Cleanup, path.string(), fault_error)) {
      code = std::error_code(fault_error, std::generic_category());
    } else {
      std::filesystem::remove(path, code);
    }
    temporary_.clear();
    if (code) {
      // Removal was refused: say so with the exact path instead of silently
      // claiming the directory is clean.
      cleanup_.failed = true;
      cleanup_.error = code.message();
      cleanup_.retained = path;
    }
  }

  std::filesystem::path target_;
  std::filesystem::path temporary_;
  std::unique_ptr<FILE, int (*)(FILE*)> stream_{nullptr, &pclose_stream};
  bool committed_ = false;
  const TransferFaultSeams* faults_ = nullptr;
  CleanupReport cleanup_;

  // pclose() reports the exit status of the stream; there is no process here,
  // so only a null pointer or a write error matters.
  static int pclose_stream(FILE* file) {
    if (file == nullptr) return 0;
    return std::fclose(file) == 0 ? 0 : -1;
  }
};

// Records a refusal on the result. Only an ordinary existing destination may
// become a confirmation: the other kinds are hard refusals that no answer from
// the user could make safe.
void record_target_refusal(TransferResult& result, const TargetCheck& check) {
  result.refusal = check.refusal;
  result.overwrite_requested = check.asks_for_overwrite();
  result.warnings.push_back(check.reason);
}

// Records a failure that happened before publication, together with whatever
// cleanup could not do. The temporary is owned by the writer, so a refused
// removal is reported with its exact path instead of being ignored.
void record_cleanup_refusal(TransferResult& result, const AtomicOutput& output) {
  if (!output.cleanup().failed) return;
  result.cleanup_failed = true;
  result.retained_temporary = output.cleanup().retained;
  result.cleanup_error = output.cleanup().error;
  result.warnings.push_back("The operating system also refused to remove the temporary file " +
                            output.cleanup().retained.string() + ": " +
                            output.cleanup().error +
                            "; nothing was published and the previous target is untouched");
}

// Records an export that stopped on a cancellation request. Nothing was
// published: the temporary is gone (a refused removal is reported with its exact
// path) and the target holds exactly what it held before.
void record_cancelled_export(TransferResult& result,
                             std::size_t rows,
                             const AtomicOutput& output,
                             const std::filesystem::path& target) {
  result.rows = rows;
  result.published = false;
  result.cancelled = true;
  result.warnings.push_back("Export cancelled after " + std::to_string(rows) + " row(s); " +
                            (std::filesystem::exists(target)
                                 ? "the existing file was left untouched"
                                 : "no file was written"));
  record_cleanup_refusal(result, output);
}

// A cancellation that arrives after the publication rename is a fact about the
// published file, not about the request: the file is there and cannot be
// un-published. `cancelled` stays false -- it promises nothing was published --
// and the honest report is the path and the row count.
void report_late_cancellation(TransferResult& result, const ExportOptions& options) {
  if (!result.published) return;
  if (!cancellation_requested(options)) return;
  result.cancelled_after_publish = true;
  result.warnings.push_back("Export cancelled after the file was published: " +
                            std::to_string(result.rows) + " row(s) are at " +
                            result.path.string() + " and cannot be un-published");
}

void record_unpublished_failure(TransferResult& result,
                                const AtomicOutput& output,
                                const std::string& message) {
  result.published = false;
  result.warnings.push_back(message);
  record_cleanup_refusal(result, output);
}

// Records a published export, which may still carry a cleanup error. A cleanup
// refusal is never described as "nothing was written": the file is there.
void record_published_export(TransferResult& result,
                             std::size_t rows,
                             const AtomicOutput& output,
                             const std::string& message) {
  result.published = true;
  result.rows = rows;
  if (message.empty()) return;
  if (!output.cleanup().failed) {
    result.warnings.push_back(message);
    return;
  }
  result.cleanup_failed = true;
  result.retained_temporary = output.cleanup().retained;
  result.cleanup_error = output.cleanup().error;
  result.warnings.push_back(message + "; the exported file is complete at " +
                            result.path.string() + ", but the temporary file " +
                            output.cleanup().retained.string() + " could not be removed: " +
                            output.cleanup().error);
}
}  // namespace

TransferResult ExportService::write_csv(const services::PageResult& page,
                                        const std::filesystem::path& target,
                                        const ExportOptions& options) const {
  TransferResult result;
  result.path = target;

  const auto check = check_export_target(target, database_.path(), options);
  if (!check.ok) {
    record_target_refusal(result, check);
    return result;
  }

  // Cancellation is honoured before a byte is written: a token that is already
  // set stops the export here, so neither the target nor a temporary is created.
  if (cancellation_requested(options)) {
    record_cancelled_export(result, 0, AtomicOutput{}, target);
    return result;
  }

  const auto policy = publication_policy(options, database_.path());
  std::string message;
  AtomicOutput output{target, options.faults};
  if (!output.open(message)) {
    record_unpublished_failure(result, output, message);
    return result;
  }

  std::string text;
  std::vector<std::string> fields;
  fields.reserve(page.columns.size());
  for (const auto& column : page.columns) fields.push_back(csv_field(column.name, false));
  text += csv_record_line(fields);
  std::size_t written = 0;
  for (const auto& row : page.rows) {
    // Checked per row: a page export is not exempt from cancellation just
    // because it is small enough to build in one buffer.
    if (cancellation_requested(options)) {
      output.discard();
      record_cancelled_export(result, written, output, target);
      return result;
    }
    fields.clear();
    fields.reserve(page.columns.size());
    for (std::size_t column = 0; column < page.columns.size(); ++column) {
      fields.push_back(column < row.size() ? csv_field(csv_cell(row[column]), false)
                                           : std::string{});
    }
    text += csv_record_line(fields);
    ++written;
    // Reported after the row is buffered and before the next cancellation check,
    // so a caller cancelling from the hook stops at a row it has seen.
    if (options.on_progress != nullptr) options.on_progress(written);
  }
  if (!output.write(text, message)) {
    record_unpublished_failure(result, output, message);
    return result;
  }
  const auto finished =
      output.finish(policy, message, [&options] { return cancellation_requested(options); });
  if (finished == FinishStatus::Cancelled) {
    record_cancelled_export(result, written, output, target);
    return result;
  }
  if (finished == FinishStatus::NotPublished) {
    record_unpublished_failure(result, output, message);
    return result;
  }
  record_published_export(result, written, output,
                          finished == FinishStatus::Published ? std::string{} : message);
  report_late_cancellation(result, options);
  return result;
}

TransferResult ExportService::write_json(const services::PageResult& page,
                                         const std::filesystem::path& target,
                                         const ExportOptions& options) const {
  TransferResult result;
  result.path = target;

  const auto check = check_export_target(target, database_.path(), options);
  if (!check.ok) {
    record_target_refusal(result, check);
    return result;
  }

  // A JSON object cannot hold two keys of the same name. Collapsing them would
  // silently drop a column, so the lossy format is refused instead.
  for (std::size_t i = 0; i < page.columns.size(); ++i) {
    for (std::size_t j = i + 1; j < page.columns.size(); ++j) {
      if (page.columns[i].name == page.columns[j].name) {
        result.warnings.push_back("Column '" + page.columns[i].name +
                                  "' appears more than once; JSON export cannot keep "
                                  "both, use CSV instead");
        return result;
      }
    }
  }

  // Cancellation before a single byte is written, exactly as for CSV.
  if (cancellation_requested(options)) {
    record_cancelled_export(result, 0, AtomicOutput{}, target);
    return result;
  }

  nlohmann::json document = nlohmann::json::array();
  std::size_t row_index = 0;
  for (const auto& row : page.rows) {
    // Same per-row check as CSV: the document is assembled in memory first, and
    // a cancelled export must not become a published file afterwards.
    if (cancellation_requested(options)) {
      record_cancelled_export(result, row_index, AtomicOutput{}, target);
      return result;
    }
    nlohmann::json record = nlohmann::json::object();
    for (std::size_t column = 0; column < page.columns.size(); ++column) {
      const database::SqlValue value =
          column < row.size() ? row[column] : database::SqlValue{};
      const std::string& name = page.columns[column].name;
      switch (value.type()) {
        case database::SqlType::Null:
          record[name] = nullptr;
          break;
        case database::SqlType::Integer:
          record[name] = std::get<std::int64_t>(value.storage());
          break;
        case database::SqlType::Real: {
          // JSON has no infinity and no NaN. Writing one would need a value the
          // format cannot read back, and turning it into NULL would quietly
          // change the data, so the export stops and says which value it was.
          const double number = std::get<double>(value.storage());
          if (!std::isfinite(number)) {
            result.warnings.push_back(
                "Row " + std::to_string(row_index + 1) + ", column '" + name + "' holds " +
                (number != number ? "NaN" : (number > 0 ? "infinity" : "-infinity")) +
                ", which JSON cannot represent; nothing was written");
            return result;
          }
          // Parsed from the shortest round-trip text so the double survives.
          record[name] = nlohmann::json::parse(format_double(number));
          break;
        }
        case database::SqlType::Text: {
          // A TEXT column can hold bytes that are not UTF-8. Serialising them
          // would throw deep inside the library, so it is checked here.
          const std::string& text = std::get<std::string>(value.storage());
          if (!is_valid_utf8(text)) {
            result.warnings.push_back(
                "Row " + std::to_string(row_index + 1) + ", column '" + name +
                "' holds text that is not valid UTF-8; JSON cannot represent it and nothing "
                "was written (CSV keeps the bytes)");
            return result;
          }
          record[name] = text;
          break;
        }
        case database::SqlType::Blob:
          // Binary is not valid JSON text. The hex object below is documented
          // and reversible, unlike a "<BLOB n bytes>" placeholder.
          record[name] = {{"$dbexplorer_blob_hex", to_hex(value.as_blob())}};
          break;
      }
    }
    document.push_back(std::move(record));
    ++row_index;
    // Reported after the record is assembled and before the next check, so a
    // cancellation from the hook stops at a row the caller has seen.
    if (options.on_progress != nullptr) options.on_progress(row_index);
  }

  std::string serialized;
  try {
    serialized = document.dump(2) + "\n";
  } catch (const std::exception& error) {
    // Anything the library still refuses (an encoding problem the check above
    // missed, say) is a failed transfer, not an exception through the caller.
    result.warnings.push_back(std::string{"JSON export failed: "} + error.what());
    return result;
  }

  const auto policy = publication_policy(options, database_.path());
  std::string message;
  AtomicOutput output{target, options.faults};
  if (!output.open(message)) {
    record_unpublished_failure(result, output, message);
    return result;
  }
  if (!output.write(serialized, message)) {
    record_unpublished_failure(result, output, message);
    return result;
  }
  const auto finished =
      output.finish(policy, message, [&options] { return cancellation_requested(options); });
  if (finished == FinishStatus::Cancelled) {
    record_cancelled_export(result, row_index, output, target);
    return result;
  }
  if (finished == FinishStatus::NotPublished) {
    record_unpublished_failure(result, output, message);
    return result;
  }
  record_published_export(result, row_index, output,
                          finished == FinishStatus::Published ? std::string{} : message);
  report_late_cancellation(result, options);
  return result;
}

TransferResult ExportService::table_to_csv(const std::string& table,
                                           const std::filesystem::path& target,
                                           long long max_rows,
                                           const ExportOptions& options) const {
  TransferResult result;
  result.path = target;

  const auto check = check_export_target(target, database_.path(), options);
  if (!check.ok) {
    record_target_refusal(result, check);
    return result;
  }

  // Cancellation before the transaction and the temporary are even started: a
  // cancelled export that is stopped here has never touched the filesystem.
  if (cancellation_requested(options)) {
    record_cancelled_export(result, 0, AtomicOutput{}, target);
    return result;
  }

  // One snapshot for the whole export: the scan runs inside a read transaction,
  // so a concurrent writer cannot make the file show a table that never existed.
  database::TransactionSession session{database_};
  try {
    session.begin(database::SessionOwner::Export, /*read_only=*/true);
  } catch (const database::DatabaseError& error) {
    result.warnings.push_back(error.what());
    return result;
  }

  const auto policy = publication_policy(options, database_.path());
  std::string message;
  AtomicOutput output{target, options.faults};
  if (!output.open(message)) {
    session.discard();
    record_unpublished_failure(result, output, message);
    return result;
  }

  // The column list and one scan, not a COUNT(*) and a schema lookup per chunk.
  std::unique_ptr<database::RowCursor> cursor;
  try {
    cursor = database_.scan("SELECT * FROM " + SchemaService::quote_identifier(table));
  } catch (const database::DatabaseError& error) {
    session.discard();
    output.discard();
    result.warnings.push_back(error.what());
    record_cleanup_refusal(result, output);
    return result;
  }

  std::string text;
  std::vector<std::string> fields;
  const std::size_t column_count = cursor->columns().size();
  fields.reserve(column_count);
  for (const auto& column : cursor->columns()) fields.push_back(csv_field(column.name, false));
  text += csv_record_line(fields);

  long long written = 0;
  std::vector<database::SqlValue> row;
  while (max_rows <= 0 || written < max_rows) {
    if (cancellation_requested(options)) {
      // Nothing is published: leaving a half-written file behind would report a
      // file that looks complete. The target keeps whatever it had before.
      session.discard();
      // The temporary is removed here rather than in the destructor: a refusal
      // has to be reported while there is still a result to report it on.
      output.discard();
      record_cancelled_export(result, static_cast<std::size_t>(written), output, target);
      return result;
    }
    bool ok = false;
    try {
      ok = cursor->next(row);
    } catch (const database::DatabaseError& error) {
      session.discard();
      output.discard();
      result.warnings.push_back(error.what());
      record_cleanup_refusal(result, output);
      return result;
    }
    if (!ok) break;
    fields.clear();
    fields.reserve(column_count);
    for (std::size_t column = 0; column < column_count; ++column) {
      fields.push_back(column < row.size() ? csv_field(csv_cell(row[column]), false)
                                           : std::string{});
    }
    text += csv_record_line(fields);
    ++written;
    // Reported before the next cancellation check, so a caller that cancels from
    // this hook stops at a row it can name instead of at a timing guess.
    if (options.on_progress != nullptr) options.on_progress(static_cast<std::size_t>(written));
    // Bounded by batch size: nothing accumulates beyond the current buffer.
    if (text.size() >= 64 * 1024) {
      if (!output.write(text, message)) {
        session.discard();
        record_unpublished_failure(result, output, message);
        return result;
      }
      text.clear();
    }
  }

  if (!output.write(text, message)) {
    session.discard();
    record_unpublished_failure(result, output, message);
    return result;
  }
  // The last reversible point. A cancellation that arrived on the final row --
  // including one requested from that row's progress callback, after which the
  // loop has nothing left to check -- is honoured here, before publication.
  const auto finished =
      output.finish(policy, message, [&options] { return cancellation_requested(options); });
  if (finished == FinishStatus::Cancelled) {
    session.discard();
    record_cancelled_export(result, static_cast<std::size_t>(written), output, target);
    return result;
  }
  if (finished == FinishStatus::NotPublished) {
    session.discard();
    record_unpublished_failure(result, output, message);
    return result;
  }
  session.commit();
  record_published_export(result, static_cast<std::size_t>(written), output,
                          finished == FinishStatus::Published ? std::string{} : message);
  report_late_cancellation(result, options);
  return result;
}

TransferResult ExportService::csv_to_table(const std::string& table,
                                           const std::filesystem::path& source,
                                           const CsvImportOptions& options) const {
  TransferResult result;
  result.path = source;

  std::ifstream input(source, std::ios::binary);
  if (!input.is_open()) {
    // No SQLite result code: this is a filesystem failure, not a database one.
    throw database::DatabaseError("Cannot open " + source.string());
  }

  const auto schema = SchemaService{database_}.describe_table(table);
  CsvReadOptions read_options;
  read_options.max_record_bytes = options.max_record_bytes;
  read_options.max_field_bytes = options.max_field_bytes;
  CsvRecordReader reader{input, read_options};

  // --- header -------------------------------------------------------------
  CsvRecord header;
  try {
    if (!reader.next(header)) {
      throw database::DatabaseError("The CSV file " + source.string() + " is empty");
    }
  } catch (const CsvError& error) {
    throw database::DatabaseError(std::string{"CSV header: "} + error.what());
  }

  // Source position -> destination column, kept for *every* header column: an
  // unknown column is skipped, but its position is remembered, so a record of
  // full width still maps each value to the right column.
  std::vector<std::optional<std::size_t>> sources;
  std::vector<std::size_t> targets;
  std::vector<std::string> names;
  sources.reserve(header.fields.size());
  targets.reserve(header.fields.size());
  names.reserve(header.fields.size());
  for (std::size_t index = 0; index < header.fields.size(); ++index) {
    const std::string& name = header.fields[index];
    if (name.empty()) {
      throw database::DatabaseError("CSV header column " + std::to_string(index + 1) +
                                    " has no name");
    }
    std::size_t match = schema.columns.size();
    for (std::size_t column = 0; column < schema.columns.size(); ++column) {
      if (schema.columns[column].name == name) {
        match = column;
        break;
      }
    }
    if (match == schema.columns.size()) {
      if (options.allow_missing_columns) {
        sources.push_back(std::nullopt);
        continue;
      }
      throw database::DatabaseError("CSV column '" + name + "' (position " +
                                    std::to_string(index + 1) +
                                    ") does not exist in " + table);
    }
    for (const std::size_t existing : targets) {
      if (existing == match) {
        throw database::DatabaseError("CSV column '" + name +
                                      "' appears more than once in the header");
      }
    }
    sources.push_back(match);
    targets.push_back(match);
    names.push_back(name);
  }
  if (targets.empty()) {
    throw database::DatabaseError("No CSV column matches a column of " + table);
  }

  std::string sql = "INSERT INTO " + SchemaService::quote_identifier(table) + " (";
  for (std::size_t i = 0; i < targets.size(); ++i) {
    if (i > 0) sql += ", ";
    sql += SchemaService::quote_identifier(schema.columns[targets[i]].name);
  }
  sql += ") VALUES (";
  for (std::size_t i = 0; i < targets.size(); ++i) sql += i == 0 ? "?1" : ", ?" + std::to_string(i + 1);
  sql += ")";

  // --- rows ---------------------------------------------------------------
  // The import owns its transaction; a grid edit transaction that is already
  // open makes `begin` throw instead of joining someone else's work. Every
  // failure below leaves the destructor to roll the whole file back, so a
  // rejected import can never commit a subset.
  database::TransactionSession session{database_};
  session.begin(database::SessionOwner::CsvImport);

  // Compiled once: an import of thousands of records must not compile the same
  // INSERT thousands of times. The statement resets and rebinds on every run.
  auto statement = database_.prepare(sql);

  try {
    CsvRecord row;
    while (reader.next(row)) {
      if (options.cancellation != nullptr && options.cancellation->cancelled()) {
        session.rollback();
        result.cancelled = true;
        result.warnings.push_back("Import cancelled after " +
                                  std::to_string(result.rows_attempted) +
                                  " record(s): nothing was committed");
        return result;
      }
      // Width is checked against the *source* header, not against the columns
      // that happened to match: skipping an unknown column must not make a
      // correctly shaped record look ragged.
      if (row.fields.size() != header.fields.size()) {
        throw database::DatabaseError(
            "Record " + std::to_string(row.start_line) + " has " +
            std::to_string(row.fields.size()) + " field(s) but the header names " +
            std::to_string(header.fields.size()) + "; the file is not imported");
      }
      std::vector<database::SqlValue> params;
      params.reserve(targets.size());
      for (std::size_t i = 0; i < sources.size(); ++i) {
        if (!sources[i].has_value()) continue;  // column skipped on purpose
        const std::string& text = row.fields[i];
        if (text.empty() && options.empty_field == CsvImportOptions::EmptyField::AsNull) {
          params.push_back(database::SqlValue{});
          continue;
        }
        // Always text: SQLite applies the declared affinity of the column, so
        // "007", "1-2" and integers beyond int64 keep their exact spelling in
        // TEXT columns instead of being mangled on the way in.
        params.push_back(database::SqlValue{text});
      }
      // Counted before the insert runs: a record the file supplied is attempted
      // whether or not the database accepts it.
      ++result.rows_attempted;
      try {
        statement->run(params);
      } catch (const database::DatabaseError& error) {
        throw database::DatabaseError("Record " + std::to_string(row.start_line) +
                                          ": " + error.what() +
                                          "; the file is not imported",
                                      error.error_code());
      }
      // Reported after the record is inside the transaction and before the next
      // cancellation check: cancelling from here stops the import at a row the
      // caller has seen, deterministically.
      if (options.on_progress != nullptr) options.on_progress(result.rows_attempted);
    }
  } catch (const CsvError& error) {
    session.rollback();
    result.warnings.push_back(error.what());
    return result;
  } catch (const database::DatabaseError& error) {
    session.rollback();
    result.warnings.push_back(error.what());
    return result;
  }

  // The loop's cancellation check runs *before* a record is read, so a
  // cancellation raised on the final record -- including one requested from the
  // last row's progress callback -- reaches end of file without ever being
  // looked at again. Checked here, while the whole file is still ours to undo:
  // once COMMIT has run it is too late, and the honest report is then `rows`.
  if (options.cancellation != nullptr && options.cancellation->cancelled()) {
    session.rollback();
    result.cancelled = true;
    result.warnings.push_back("Import cancelled after " +
                              std::to_string(result.rows_attempted) +
                              " record(s): nothing was committed");
    return result;
  }

  // The stream must have ended cleanly: a truncated file is a failure, not EOF.
  if (input.bad()) {
    session.rollback();
    result.warnings.push_back("Reading " + source.string() + " failed");
    return result;
  }

  try {
    session.commit();
  } catch (const database::DatabaseError& error) {
    result.warnings.push_back(error.what());
    return result;
  }
  // Only a committed import counts as imported rows.
  result.rows = result.rows_attempted;
  // A cancellation that lands once COMMIT has run is a fact about the database,
  // not about the request: those rows are in and are no longer ours to discard.
  // It is reported as what happened -- committed rows -- rather than folded into
  // `cancelled`, which would promise the user nothing was committed and invite
  // a retry that duplicates them.
  if (options.cancellation != nullptr && options.cancellation->cancelled()) {
    result.cancelled_after_commit = true;
    result.warnings.push_back("Import cancelled after the commit: " +
                              std::to_string(result.rows) +
                              " record(s) are committed and cannot be rolled back");
  }
  return result;
}

std::string describe_transfer_outcome(const TransferResult& result) {
  // Built from the outcome fields, never from warning text: a message that only
  // reads like a fact must not become the fact the user is shown.
  if (result.cancelled) {
    return "Cancelled after " + std::to_string(result.rows) +
           " row(s): nothing was published and the previous target is untouched";
  }
  if (!result.published) {
    if (result.warnings.empty()) return "Nothing was written";
    std::string text = result.warnings.front();
    if (result.cleanup_failed) {
      text += " The temporary file " + result.retained_temporary.string() +
              " could not be removed: " + result.cleanup_error;
    }
    return text;
  }
  std::string text = "Wrote " + std::to_string(result.rows) + " row(s) to " +
                     result.path.string();
  // A cancellation that landed after publication is reported as the published
  // file it is, with its path: saying "nothing was published" about a file that
  // exists is the one thing this sentence must never do.
  if (result.cancelled_after_publish) {
    text = "Cancelled after the file was published: " + text +
           "; the cancellation arrived too late to un-publish it";
  }
  if (result.cleanup_failed) {
    // Published *and* a cleanup error: two facts, both stated.
    text += ", but the temporary file " + result.retained_temporary.string() +
            " could not be removed: " + result.cleanup_error;
  }
  return text;
}

}  // namespace dbexplorer::services
