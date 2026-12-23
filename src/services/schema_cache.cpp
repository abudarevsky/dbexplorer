#include "dbexplorer/services/schema_cache.hpp"

#include <utility>

#include "dbexplorer/database/database_error.hpp"

namespace dbexplorer::services {

const std::vector<models::ObjectInfo>& SchemaCache::objects() const {
  if (!objects_loaded_) {
    ++misses_;
    objects_ = service_.list_all_objects();
    objects_loaded_ = true;
  } else {
    ++hits_;
  }
  return objects_;
}

const models::TableSchema& SchemaCache::describe(const std::string& table) const {
  const auto existing = schemas_.find(table);
  if (existing != schemas_.end()) {
    ++hits_;
    return existing->second;
  }
  ++misses_;
  auto inserted = schemas_.emplace(table, service_.describe_table(table));
  return inserted.first->second;
}

const std::vector<models::IndexInfo>& SchemaCache::indexes_for(const std::string& table) const {
  const auto existing = indexes_.find(table);
  if (existing != indexes_.end()) {
    ++hits_;
    return existing->second;
  }
  ++misses_;
  auto inserted = indexes_.emplace(table, service_.list_index_details(table));
  return inserted.first->second;
}

const std::vector<models::TriggerInfo>& SchemaCache::triggers_for(const std::string& table) const {
  const auto existing = triggers_.find(table);
  if (existing != triggers_.end()) {
    ++hits_;
    return existing->second;
  }
  ++misses_;
  auto inserted = triggers_.emplace(table, service_.list_triggers_for(table));
  return inserted.first->second;
}

long long SchemaCache::row_count(const std::string& table) const {
  const auto existing = row_counts_.find(table);
  if (existing != row_counts_.end()) {
    ++hits_;
    return existing->second;
  }
  ++misses_;
  auto inserted = row_counts_.emplace(table, service_.count_rows(table));
  return inserted.first->second;
}

std::optional<long long> SchemaCache::memoised_row_count(
    const std::string& table, const std::string& filter) const {
  if (filter.empty()) return row_count(table);
  const FilteredCountKey key{table, filter};
  const auto existing = filtered_counts_.find(key);
  if (existing == filtered_counts_.end()) {
    ++misses_;
    return std::nullopt;
  }
  ++hits_;
  return existing->second;
}

void SchemaCache::remember_row_count(const std::string& table,
                                     const std::string& filter,
                                     long long count) {
  if (filter.empty()) return;
  const FilteredCountKey key{table, filter};
  const auto existing = filtered_counts_.find(key);
  if (existing != filtered_counts_.end()) {
    existing->second = count;
    return;
  }
  // Bounded: typing through many filters must not grow it without limit, and a
  // forgotten filtered count is cheap to measure again.
  if (filtered_counts_.size() >= kFilteredCountLimit) filtered_counts_.clear();
  filtered_counts_.emplace(std::move(key), count);
}

bool SchemaCache::has_unique_index_on(const std::string& table,
                                      const std::vector<std::string>& columns) const {
  // Cheap enough to recompute and safe to keep out of the mutable cache: it is
  // only asked about keys during editing, never while rendering.
  return service_.has_unique_index_on(table, columns);
}

void SchemaCache::invalidate_rows(const std::string& table) {
  row_counts_.erase(table);
  // Compared component by component: a prefix test on a joined key would drop
  // every table whose name merely starts with this one.
  for (auto it = filtered_counts_.begin(); it != filtered_counts_.end();) {
    if (it->first.table == table) {
      it = filtered_counts_.erase(it);
    } else {
      ++it;
    }
  }
}

void SchemaCache::invalidate_rows_after_write(const std::string& table) {
  bool indirect = false;
  try {
    // A trigger on the written table, or any declared foreign key pointing at it,
    // can rewrite rows of another table inside the same statement. Both are read
    // from SQLite rather than guessed; when that read fails the spread is unknown,
    // so the conservative answer is taken.
    indirect = !service_.list_triggers_for(table).empty() ||
               referenced_by_foreign_key(table);
  } catch (const database::DatabaseError&) {
    indirect = true;
  }
  if (indirect) {
    invalidate_row_counts();
    return;
  }
  invalidate_rows(table);
}

bool SchemaCache::referenced_by_foreign_key(const std::string& table) {
  const auto known = referenced_by_fk_.find(table);
  if (known != referenced_by_fk_.end()) return known->second;
  const bool referenced = service_.is_referenced_by_foreign_key(table);
  referenced_by_fk_.emplace(table, referenced);
  return referenced;
}

void SchemaCache::invalidate_row_counts() {
  row_counts_.clear();
  filtered_counts_.clear();
}

void SchemaCache::invalidate() {
  objects_loaded_ = false;
  objects_.clear();
  schemas_.clear();
  indexes_.clear();
  triggers_.clear();
  referenced_by_fk_.clear();
  row_counts_.clear();
  filtered_counts_.clear();
}

}  // namespace dbexplorer::services
