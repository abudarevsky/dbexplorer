#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "dbexplorer/models/schema.hpp"
#include "dbexplorer/services/schema_service.hpp"

namespace dbexplorer::services {

// Memoised metadata for one database connection.
//
// The UI used to read sqlite_master, PRAGMA table_info, index and trigger lists
// (and COUNT(*)) while rendering, so every repaint re-queried the same
// unchanged schema. Everything here is loaded once per table and invalidated
// explicitly, so rendering costs no queries at all.
//
// Concurrent changes: a count or a schema entry can go stale when another
// connection writes to the same file. `invalidate()` is called after anything
// this application does that could change the schema, and the user can force a
// reload with F5.
class SchemaCache {
 public:
  explicit SchemaCache(SchemaService& service) : service_(service) {}

  // Objects for the sidebar. Loaded on first use, then served from the cache.
  // Filling the cache is a side effect the caller cannot see, so the readers are
  // const: a cache is logically read-only.
  [[nodiscard]] const std::vector<models::ObjectInfo>& objects() const;
  // Columns, keys and the CREATE statement of one table.
  [[nodiscard]] const models::TableSchema& describe(const std::string& table) const;
  [[nodiscard]] const std::vector<models::IndexInfo>& indexes_for(const std::string& table) const;
  [[nodiscard]] const std::vector<models::TriggerInfo>& triggers_for(
      const std::string& table) const;
  // Exact row count, measured once per table until the cache is invalidated.
  [[nodiscard]] long long row_count(const std::string& table) const;
  // A filtered count depends on the filter text, so it is remembered under both.
  // The measurement belongs to `TableDataService`, which is the only thing that
  // knows what a filter means here; the cache only remembers the answer, so a
  // filtered result does not run the same COUNT(*) on every page.
  //
  // The two parts are kept as a pair and never joined into one string: joining
  // them, even with a separator, makes ("a", "bc") and ("ab", "c") look alike,
  // and a remembered count would then be reported for the wrong question.
  struct FilteredCountKey {
    std::string table;
    std::string filter;

    friend bool operator==(const FilteredCountKey&, const FilteredCountKey&) = default;
  };
  struct FilteredCountKeyHash {
    std::size_t operator()(const FilteredCountKey& key) const noexcept {
      const std::size_t table = std::hash<std::string>{}(key.table);
      const std::size_t filter = std::hash<std::string>{}(key.filter);
      // Mixing both parts keeps the pair from collapsing onto one bucket pattern.
      return table ^ (filter + 0x9e3779b97f4a7c15ULL + (table << 6) + (table >> 2));
    }
  };

  [[nodiscard]] std::optional<long long> memoised_row_count(
      const std::string& table, const std::string& filter) const;
  void remember_row_count(const std::string& table, const std::string& filter,
                          long long count);

  // Unique index covering exactly `columns`; computed per table and cached.
  [[nodiscard]] bool has_unique_index_on(const std::string& table,
                                         const std::vector<std::string>& columns) const;

  // Drops everything. Call after DDL, after a commit/rollback that changed
  // structure, and when the user asks for a refresh.
  void invalidate();

  // Forgets the row counts of one table, leaving the schema alone. Call after
  // anything that can change how many rows it holds: a committed edit, a
  // rollback that undid one, an import, or a trigger firing underneath a write.
  // Exact: only the entries whose key names this table go, so ("ab", "c")
  // survives `invalidate_rows("a")` and is never aliased onto ("a", "bc").
  void invalidate_rows(const std::string& table);
  // Forgets every row count, for a statement whose target is not known — a SQL
  // script can write to any table, or a settle path that cannot see what the
  // transaction it ended contained.
  void invalidate_row_counts();
  // Forgets what a write to `table` can have changed. A write always changes
  // `table`, so its own entries go exactly; but a trigger defined on it, or a
  // foreign key in another table that references it (`ON DELETE CASCADE`, a
  // deferred check), can rewrite rows of a table this cache has already counted.
  // Where that is possible the spread cannot be attributed to one name, so every
  // remembered count is dropped instead of guessing.
  void invalidate_rows_after_write(const std::string& table);
  // Number of remembered filtered counts. Bounded on purpose: a session that
  // types through many filters must not grow the cache without limit, and a
  // forgotten filtered count is cheap to measure again.
  [[nodiscard]] std::size_t filtered_count_entries() const noexcept {
    return filtered_counts_.size();
  }
  [[nodiscard]] bool loaded() const noexcept { return objects_loaded_; }
  // Number of metadata queries this cache has passed through, so a test can
  // prove that rendering does not re-query.
  [[nodiscard]] long long misses() const noexcept { return misses_; }
  [[nodiscard]] long long hits() const noexcept { return hits_; }

 private:
  SchemaService& service_;
  mutable bool objects_loaded_ = false;
  mutable std::vector<models::ObjectInfo> objects_;
  mutable std::unordered_map<std::string, models::TableSchema> schemas_;
  mutable std::unordered_map<std::string, std::vector<models::IndexInfo>> indexes_;
  mutable std::unordered_map<std::string, std::vector<models::TriggerInfo>> triggers_;
  mutable std::unordered_map<std::string, long long> row_counts_;
  // Whether a declared foreign key points at a table. The answer depends on
  // structure alone, so it is remembered with the rest of the schema and dropped
  // by `invalidate()`; without it, every write would describe every table of the
  // database again to find out whether the write could have reached elsewhere.
  mutable std::unordered_map<std::string, bool> referenced_by_fk_;

  [[nodiscard]] bool referenced_by_foreign_key(const std::string& table);
  // Keyed by the (table, filter) pair itself, never by a concatenation of the two.
  mutable std::unordered_map<FilteredCountKey, long long, FilteredCountKeyHash>
      filtered_counts_;
  static constexpr std::size_t kFilteredCountLimit = 64;
  mutable long long misses_ = 0;
  mutable long long hits_ = 0;
};

}  // namespace dbexplorer::services
