// ============================================================================
//  ezdb.hpp  —  A tiny file-based database library (header-only)
// ============================================================================
//
//  HOW IT WORKS (the big picture):
//    - A Database is a FOLDER on your disk.
//    - A Table is a CSV FILE inside that folder (e.g. "users.csv").
//    - A Record is one ROW of that file. Every record automatically
//      gets a unique numeric "id" you can use to find/update/delete it.
//
//  Data is saved to disk automatically after every change, so nothing
//  is lost when the program closes.
//
//  Requirements: standard C++17 only (no external libraries).
//  Usage in any project:   #include "ezdb.hpp"
// ============================================================================

#pragma once

#include <filesystem>   // create folders, list files (C++17)
#include <fstream>      // read/write files
#include <iostream>
#include <map>
#include <optional>     // a value that may or may not exist (C++17)
#include <sstream>      // build/split strings
#include <string>
#include <vector>

namespace ezdb {

// A Record is simply a dictionary: column name -> value (both text).
// Example: { {"id","1"}, {"name","Anna"}, {"age","30"} }
using Record = std::map<std::string, std::string>;

// A ForeignKey says: "the values of this column must be ids that exist in
// another table". Example: column "user_id" references table "users".
// When `unique` is true, no two records may reference the same target
// record — that turns the usual one-to-many link into a one-to-one link.
struct ForeignKey {
    std::string column;           // e.g. "user_id"
    std::string referencesTable;  // e.g. "users"
    bool unique = false;          // true = one-to-one instead of one-to-many
};

// ----------------------------------------------------------------------------
// CSV helpers (internal details — you never need to call these yourself).
// They make sure values containing commas, quotes or newlines are stored
// safely inside the CSV file.
// ----------------------------------------------------------------------------
namespace detail {

    // Wrap a value in quotes if it contains special characters.
    inline std::string escapeCsvField(const std::string& value) {
        bool needsQuotes = value.find_first_of(",\"\n") != std::string::npos;
        if (!needsQuotes) {
            return value;
        }
        std::string escaped = "\"";
        for (char c : value) {
            if (c == '"') escaped += "\"\"";  // a quote becomes two quotes
            else          escaped += c;
        }
        escaped += "\"";
        return escaped;
    }

    // Split one CSV line into its fields (understands quoted fields).
    inline std::vector<std::string> parseCsvLine(const std::string& line) {
        std::vector<std::string> fields;
        std::string current;
        bool insideQuotes = false;

        for (size_t i = 0; i < line.size(); ++i) {
            char c = line[i];
            if (insideQuotes) {
                if (c == '"' && i + 1 < line.size() && line[i + 1] == '"') {
                    current += '"';  // "" inside quotes means a literal quote
                    ++i;
                } else if (c == '"') {
                    insideQuotes = false;
                } else {
                    current += c;
                }
            } else {
                if (c == '"') {
                    insideQuotes = true;
                } else if (c == ',') {
                    fields.push_back(current);
                    current.clear();
                } else {
                    current += c;
                }
            }
        }
        fields.push_back(current);
        return fields;
    }

} // namespace detail

// ============================================================================
//  Table — one CSV file holding records with the same columns.
// ============================================================================
class Table {
public:
    Table(std::string name,
          std::vector<std::string> columns,
          std::filesystem::path filePath)
        : name_(std::move(name)),
          columns_(std::move(columns)),
          filePath_(std::move(filePath)) {}

    const std::string& name() const { return name_; }
    const std::vector<std::string>& columns() const { return columns_; }
    size_t recordCount() const { return records_.size(); }

    // The foreign keys of this table (managed by the Database).
    const std::vector<ForeignKey>& foreignKeys() const { return foreignKeys_; }
    void setForeignKeys(std::vector<ForeignKey> foreignKeys) {
        foreignKeys_ = std::move(foreignKeys);
    }

    // ---- CREATE -------------------------------------------------------------
    // Insert a new record. You provide the values, the table assigns the id.
    // Returns the id of the new record.
    long insert(const Record& values) {
        Record record;
        record["id"] = std::to_string(nextId_);
        for (const std::string& column : columns_) {
            if (column == "id") continue;
            auto it = values.find(column);
            record[column] = (it != values.end()) ? it->second : "";
        }
        records_.push_back(record);
        ++nextId_;
        save();
        return nextId_ - 1;
    }

    // ---- READ ---------------------------------------------------------------
    // All records in the table.
    const std::vector<Record>& selectAll() const { return records_; }

    // Find one record by its id. Returns "nothing" if the id does not exist.
    std::optional<Record> findById(long id) const {
        for (const Record& record : records_) {
            if (record.at("id") == std::to_string(id)) {
                return record;
            }
        }
        return std::nullopt;
    }

    // Find every record where a column has exactly the given value.
    std::vector<Record> findWhere(const std::string& column,
                                  const std::string& value) const {
        std::vector<Record> results;
        for (const Record& record : records_) {
            auto it = record.find(column);
            if (it != record.end() && it->second == value) {
                results.push_back(record);
            }
        }
        return results;
    }

    // ---- UPDATE -------------------------------------------------------------
    // Change some columns of the record with the given id.
    // Returns true if the record was found and updated.
    bool update(long id, const Record& newValues) {
        for (Record& record : records_) {
            if (record.at("id") == std::to_string(id)) {
                for (const auto& [column, value] : newValues) {
                    if (column == "id") continue;  // the id never changes
                    if (record.count(column)) {
                        record[column] = value;
                    }
                }
                save();
                return true;
            }
        }
        return false;
    }

    // ---- DELETE -------------------------------------------------------------
    // Remove the record with the given id. Returns true if it existed.
    bool remove(long id) {
        for (size_t i = 0; i < records_.size(); ++i) {
            if (records_[i].at("id") == std::to_string(id)) {
                records_.erase(records_.begin() + i);
                save();
                return true;
            }
        }
        return false;
    }

    // ---- PERSISTENCE (saving/loading the CSV file) ---------------------------
    // Write the whole table to its CSV file. Called automatically on changes.
    void save() const {
        std::ofstream file(filePath_);
        // First line: the column names (the "header").
        for (size_t i = 0; i < columns_.size(); ++i) {
            if (i > 0) file << ",";
            file << detail::escapeCsvField(columns_[i]);
        }
        file << "\n";
        // Then one line per record.
        for (const Record& record : records_) {
            for (size_t i = 0; i < columns_.size(); ++i) {
                if (i > 0) file << ",";
                file << detail::escapeCsvField(record.at(columns_[i]));
            }
            file << "\n";
        }
    }

    // Read the table back from its CSV file (used when the database opens).
    void load() {
        records_.clear();
        nextId_ = 1;

        std::ifstream file(filePath_);
        if (!file) return;  // file does not exist yet — empty table

        std::string line;
        if (!std::getline(file, line)) return;      // header line
        columns_ = detail::parseCsvLine(line);

        while (std::getline(file, line)) {
            if (line.empty()) continue;
            std::vector<std::string> fields = detail::parseCsvLine(line);
            Record record;
            for (size_t i = 0; i < columns_.size() && i < fields.size(); ++i) {
                record[columns_[i]] = fields[i];
            }
            records_.push_back(record);

            // Keep nextId_ bigger than every id we have seen.
            long id = std::stol(record["id"]);
            if (id >= nextId_) nextId_ = id + 1;
        }
    }

private:
    std::string name_;
    std::vector<std::string> columns_;   // always starts with "id"
    std::vector<Record> records_;
    std::filesystem::path filePath_;
    long nextId_ = 1;                    // the id the next insert will get
    std::vector<ForeignKey> foreignKeys_;
};

// ============================================================================
//  Database — a folder containing one CSV file per table.
// ============================================================================
class Database {
public:
    // Open (or create) the database at the given folder path.
    // Every existing .csv file in the folder is loaded as a table.
    explicit Database(const std::filesystem::path& folder) : folder_(folder) {
        std::filesystem::create_directories(folder_);
        for (const auto& entry : std::filesystem::directory_iterator(folder_)) {
            if (entry.path().extension() == ".csv") {
                std::string tableName = entry.path().stem().string();
                Table table(tableName, {}, entry.path());
                table.load();
                tables_.emplace(tableName, std::move(table));
            }
        }
        loadSchema();  // read the saved foreign-key relationships
    }

    const std::filesystem::path& folder() const { return folder_; }

    // Create a new table with the given columns. An "id" column (the primary
    // key) is always added automatically as the first column. You can also
    // pass foreign keys, e.g. {{"user_id", "users"}}.
    // Returns nullptr if a table with that name already exists.
    Table* createTable(const std::string& name,
                       std::vector<std::string> columns,
                       std::vector<ForeignKey> foreignKeys = {}) {
        if (tables_.count(name)) {
            return nullptr;
        }
        columns.insert(columns.begin(), "id");
        Table table(name, columns, folder_ / (name + ".csv"));
        table.setForeignKeys(std::move(foreignKeys));
        table.save();  // create the file right away
        auto [it, inserted] = tables_.emplace(name, std::move(table));
        saveSchema();
        return &it->second;
    }

    // Get a table by name, or nullptr if it does not exist.
    Table* getTable(const std::string& name) {
        auto it = tables_.find(name);
        return (it != tables_.end()) ? &it->second : nullptr;
    }

    // Delete a table and its file from disk. Returns true if it existed.
    bool dropTable(const std::string& name) {
        auto it = tables_.find(name);
        if (it == tables_.end()) return false;
        tables_.erase(it);
        std::filesystem::remove(folder_ / (name + ".csv"));
        saveSchema();
        return true;
    }

    // ---- REFERENTIAL INTEGRITY CHECKS --------------------------------------
    // These return an empty string when everything is fine,
    // or a human-readable error message when the operation must be refused.

    // Before insert/update: every foreign-key value must be the id of an
    // existing record in the referenced table (empty values mean "no link").
    // `excludeId` is the id of the record being updated (so it doesn't
    // collide with itself when checking a one-to-one column); pass -1 when
    // inserting a brand new record.
    std::string checkForeignKeys(const Table& table, const Record& values, long excludeId = -1) const {
        for (const ForeignKey& fk : table.foreignKeys()) {
            auto it = values.find(fk.column);
            if (it == values.end() || it->second.empty()) continue;

            auto target = tables_.find(fk.referencesTable);
            if (target == tables_.end()) {
                return "Referenced table '" + fk.referencesTable + "' no longer exists.";
            }
            bool found = false;
            try {
                found = target->second.findById(std::stol(it->second)).has_value();
            } catch (...) { /* not a number -> not a valid id */ }
            if (!found) {
                return "Invalid " + fk.column + ": table '" + fk.referencesTable
                     + "' has no record with id '" + it->second + "'.";
            }

            if (fk.unique) {
                for (const Record& existing : table.selectAll()) {
                    auto existingValue = existing.find(fk.column);
                    if (existingValue == existing.end() || existingValue->second != it->second) continue;
                    if (std::stol(existing.at("id")) == excludeId) continue;
                    return "Duplicate " + fk.column + ": " + fk.referencesTable + " #" + it->second
                         + " is already linked to another record (this is a one-to-one relationship).";
                }
            }
        }
        return "";
    }

    // Before deleting a record: no other table may still point to it.
    std::string checkRecordNotReferenced(const std::string& tableName, long id) const {
        for (const auto& [otherName, other] : tables_) {
            for (const ForeignKey& fk : other.foreignKeys()) {
                if (fk.referencesTable != tableName) continue;
                if (!other.findWhere(fk.column, std::to_string(id)).empty()) {
                    return "Cannot delete record " + std::to_string(id)
                         + ": it is still referenced by table '" + otherName
                         + "' (column " + fk.column + ").";
                }
            }
        }
        return "";
    }

    // Before dropping a table: no other table may reference it.
    std::string checkTableNotReferenced(const std::string& tableName) const {
        for (const auto& [otherName, other] : tables_) {
            if (otherName == tableName) continue;
            for (const ForeignKey& fk : other.foreignKeys()) {
                if (fk.referencesTable == tableName) {
                    return "Cannot delete table '" + tableName + "': table '"
                         + otherName + "' references it (column " + fk.column + ").";
                }
            }
        }
        return "";
    }

    // Names of all tables in this database.
    std::vector<std::string> tableNames() const {
        std::vector<std::string> names;
        for (const auto& [name, table] : tables_) {
            names.push_back(name);
        }
        return names;
    }

private:
    // The foreign keys of all tables are saved in "schema.txt" inside the
    // database folder, one per line:   contacts.user_id=users
    // A one-to-one column gets a ":UNIQUE" suffix:   profiles.user_id=users:UNIQUE
    void saveSchema() const {
        std::ofstream file(folder_ / "schema.txt");
        for (const auto& [name, table] : tables_) {
            for (const ForeignKey& fk : table.foreignKeys()) {
                file << name << "." << fk.column << "=" << fk.referencesTable;
                if (fk.unique) file << ":UNIQUE";
                file << "\n";
            }
        }
    }

    void loadSchema() {
        std::ifstream file(folder_ / "schema.txt");
        if (!file) return;

        std::map<std::string, std::vector<ForeignKey>> byTable;
        std::string line;
        while (std::getline(file, line)) {
            size_t dot = line.find('.');
            size_t equals = line.find('=');
            if (dot == std::string::npos || equals == std::string::npos) continue;
            std::string tableName = line.substr(0, dot);
            std::string rest = line.substr(equals + 1);
            size_t colon = rest.find(':');
            std::string target = (colon == std::string::npos) ? rest : rest.substr(0, colon);
            bool isUnique = (colon != std::string::npos) && (rest.substr(colon + 1) == "UNIQUE");
            ForeignKey fk{line.substr(dot + 1, equals - dot - 1), target, isUnique};
            byTable[tableName].push_back(fk);
        }
        for (auto& [tableName, fks] : byTable) {
            auto it = tables_.find(tableName);
            if (it != tables_.end()) it->second.setForeignKeys(std::move(fks));
        }
    }

    std::filesystem::path folder_;
    std::map<std::string, Table> tables_;
};

} // namespace ezdb
