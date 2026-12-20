#include "dbexplorer/services/schema_cache.hpp"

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

bool SchemaCache::has_unique_index_on(const std::string& table,
                                      const std::vector<std::string>& columns) const {
  // Cheap enough to recompute and safe to keep out of the mutable cache: it is
  // only asked about keys during editing, never while rendering.
  return service_.has_unique_index_on(table, columns);
}

void SchemaCache::invalidate() {
  objects_loaded_ = false;
  objects_.clear();
  schemas_.clear();
  indexes_.clear();
  triggers_.clear();
  row_counts_.clear();
}

}  // namespace dbexplorer::services
