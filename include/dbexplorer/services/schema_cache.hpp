#pragma once

#include <string>
#include <unordered_map>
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

  // Unique index covering exactly `columns`; computed per table and cached.
  [[nodiscard]] bool has_unique_index_on(const std::string& table,
                                         const std::vector<std::string>& columns) const;

  // Drops everything. Call after DDL, after a commit/rollback that changed
  // structure, and when the user asks for a refresh.
  void invalidate();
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
  mutable long long misses_ = 0;
  mutable long long hits_ = 0;
};

}  // namespace dbexplorer::services
